/*
 * wb_lv_parse.c -- the grammar: expressions, statements and blocks, plus the
 * AST pool. Lua 5.4 syntax throughout. See wb_lv_internal.h.
 */
#include "wb_lv_internal.h"

#include <stdlib.h>
#include <string.h>

pool *wb_lv_pool_get(wb_lv *L) {
    if (L->pool && L->pool->cnt < WB_LV_MAX_EX) return L->pool;
    pool *p = (pool *)wb_lv_arena_alloc(L, sizeof(pool));
    if (!p) return L->pool;
    p->cnt = 0; p->next = L->pool; p->owner = L;
    L->pool = p;
    return p;
}

/* Nodes are never freed and the AST is held together by raw pointers into the
 * block, so the block cannot be reallocated -- a full block is CHAINED and the
 * parser's current block moves to the new one. (Fixed pool: the 65,536th node in
 * a process made every later load() fail with "out of AST pool";
 * constructs.lua compiles 200,000 chunks.) */
static ex *espawn_at(pool **pp) {
    pool *p = *pp;
    if (!p || p->cnt >= WB_LV_MAX_EX) {
        pool *np = (pool *)wb_lv_arena_alloc(p ? p->owner : NULL, sizeof(pool));
        if (!np) return NULL;
        np->cnt = 0; np->next = p; np->owner = p ? p->owner : NULL;
        *pp = np;
        p = np;
    }
    memset(&p->n[p->cnt], 0, sizeof(ex));
    return &p->n[p->cnt++];
}
#define espawn(PL) espawn_at(&(PL))

static int tok_is(parser *P, int type) { return P->cur.type == type; }

/* Render the current token the way PUC's luaX_token2str does, for the
 * " near '<token>'" suffix every syntax error carries. */
static const char *tok_text(parser *P, char *buf, size_t cap) {
    int t = P->cur.type;
    if (t == T_EOF) return "<eof>";
    /* PUC's luaX_token2str/txtToken: a name, a string or a numeral is quoted with
     * its RAW source text ('[[a]]', ''aa'', '1.000'), a single-byte symbol is
     * quoted as itself ('<<') and a non-printable byte as '<\N>'. */
    if (t == T_NAME || t == T_STR || t == T_INT || t == T_NUM) {
        size_t l = (P->cur.end > P->cur.start) ? P->cur.end - P->cur.start : 0;
        if (l > 60) l = 60;
        snprintf(buf, cap, "'%.*s'", (int)l, P->src + P->cur.start);
        return buf;
    }
    if (t > 0 && t < 256) {
        if (t >= 32 && t < 127) snprintf(buf, cap, "'%c'", (char)t);
        else snprintf(buf, cap, "'<\\%d>'", t);
        return buf;
    }
    switch (t) {
    case T_AND: return "'and'"; case T_BREAK: return "'break'"; case T_DO: return "'do'";
    case T_ELSE: return "'else'"; case T_ELSEIF: return "'elseif'"; case T_END: return "'end'";
    case T_FALSE: return "'false'"; case T_FOR: return "'for'"; case T_FUNCTION: return "'function'";
    case T_GOTO: return "'goto'"; case T_IF: return "'if'"; case T_IN: return "'in'";
    case T_LOCAL: return "'local'"; case T_NIL: return "'nil'"; case T_NOT: return "'not'";
    case T_OR: return "'or'"; case T_REPEAT: return "'repeat'"; case T_RETURN: return "'return'";
    case T_THEN: return "'then'"; case T_TRUE: return "'true'"; case T_UNTIL: return "'until'";
    case T_WHILE: return "'while'";
    case T_CONCAT: return "'..'"; case T_DOTS: return "'...'"; case T_EQ: return "'=='";
    case T_NE: return "'~='"; case T_LE: return "'<='"; case T_GE: return "'>='";
    case T_IDIV: return "'//'"; case T_SHL: return "'<<'"; case T_SHR: return "'>>'";
    case T_DBCOLON: return "'::'";
    default: return "<token>";
    }
}

static void perr_here(parser *P, const char *msg) {
    char tb[96];
    const char *txt = tok_text(P, tb, sizeof tb);
    char full[256];
    if (txt[0] == '<') snprintf(full, sizeof full, "%s near %s", msg, txt);
    else snprintf(full, sizeof full, "%s near %s", msg, txt);
    wb_lv_perr_plain(P, full);
}

static void expect(parser *P, int type, const char *what) {
    if (!tok_is(P, type)) perr_here(P, what);
    if (!P->err) wb_lv_next_tok(P);
}

static ex *parse_expr(parser *P);
static ex *parse_stmt(parser *P);
/* Is `nm` a <const> local that is still in scope? */
static int const_local(parser *P, const char *nm) {
    for (int i = P->nconst - 1; i >= 0; i--)
        /* <close> is const-like: Lua refuses to assign to it as well. */
        if (!strcmp(P->cname[i], nm)) return P->cflag[i] != 0;
    return 0;
}

/* the block we are inside right now: the innermost id on the entry stack.
 * P->blkid is monotonic and stale after a nested block closes. */
static int cur_blk(parser *P) {
    return P->nblkstk ? P->blkstk[P->nblkstk - 1] : P->blkid;
}

/* the SCOPED local stack: pushed per declaration, popped at block exit, so a
 * name resolves exactly as Lua does at that point. (The goto analysis above
 * deliberately uses a list that never rewinds; this one must.) */
static void scope_push(parser *P, const char *nm) {
    if (P->nsc >= P->csc) {
        int nc = P->csc ? P->csc * 2 : 32;
        const char **nn = (const char **)realloc(P->scname, (size_t)nc * sizeof(*nn));
        int *nb = (int *)realloc(P->scblk, (size_t)nc * sizeof(*nb));
        int *nf = (int *)realloc(P->scfn, (size_t)nc * sizeof(*nf));
        int *nd = (int *)realloc(P->scdecl, (size_t)nc * sizeof(*nd));
        if (!nn || !nb || !nf || !nd) return;
        P->scname = nn; P->scblk = nb; P->scfn = nf; P->scdecl = nd; P->csc = nc;
    }
    /* PUC's MAXVARS: at most 200 active locals per function (errors.lua:690-696
     * declares 302 and requires "too many local variables" plus the line). */
    {
        /* Count only locals whose block is still OPEN: the scope list is not
         * rewound at every block end, so a long chunk full of `do ... end` blocks
         * accumulated hundreds of dead entries and a legal 1100-line chunk failed
         * (locals.lua:1122). PUC limits ACTIVE locals. */
        int live = 0;
        for (int i = 0; i < P->nsc; i++) {
            if (P->scfn[i] != P->fnid) continue;
            int open = 0;
            for (int k = 0; k < P->nblkstk; k++) if (P->blkstk[k] == P->scblk[i]) { open = 1; break; }
            if (open) live++;
        }
        if (live >= 200) {
            char m[128];
            snprintf(m, sizeof m, "too many local variables (limit is 200) in function at line %d",
                     (P->fnid < P->cufline && P->ufline[P->fnid] > 0) ? P->ufline[P->fnid]
                                                                     : P->cur.line);
            perr_here(P, m);
            return;
        }
    }
    P->scname[P->nsc] = nm; P->scblk[P->nsc] = cur_blk(P); P->scfn[P->nsc] = P->fnid;
    P->scdecl[P->nsc] = P->ndecl++;         /* the cell identity of this local */
    P->nsc++;
}

static int push_local(parser *P, const char *nm, int attr) {
    if (P->nconst >= P->cconst) {
        int nc = P->cconst ? P->cconst * 2 : 32;
        P->cname = (const char **)realloc(P->cname, (size_t)nc * sizeof(*P->cname));
        P->cdep  = (int *)realloc(P->cdep, (size_t)nc * sizeof(*P->cdep));
        P->cflag = (int *)realloc(P->cflag, (size_t)nc * sizeof(*P->cflag));
        P->vblk  = (int *)realloc(P->vblk,  (size_t)nc * sizeof(*P->vblk));
        P->cconst = nc;
    }
    P->cname[P->nconst] = nm; P->cdep[P->nconst] = P->blk; P->cflag[P->nconst] = attr;
    P->vblk[P->nconst] = cur_blk(P);
    int decl = P->ndecl;
    scope_push(P, nm);
    /* this list never rewinds, so a goto can compare against it across blocks */
    if (P->nall >= P->call) {
        int na = P->call ? P->call * 2 : 32;
        const char **nn = (const char **)realloc(P->allname, (size_t)na * sizeof(*nn));
        int *nb = (int *)realloc(P->allblk, (size_t)na * sizeof(*nb));
        if (nn) P->allname = nn;
        if (nb) P->allblk = nb;
        if (nn && nb) P->call = na;
    }
    if (P->nall < P->call) { P->allname[P->nall] = nm; P->allblk[P->nall] = cur_blk(P); P->nall++; }
    P->nconst++;
    return decl;
}

static ex *parse_block(parser *P, int *matched);
static ex *parse_simple(parser *P);
static ex *parse_prefix(parser *P);
static ex *parse_funcbody(parser *P, const char *name, int is_method);

/* ---- parse-time control-flow validation ---------------------------------
 * Lua 5.4 rejects `break` outside a loop and `goto` with no visible label at
 * COMPILE time. A label is visible to a goto declared in the same block or any
 * enclosing block (forward labels resolve when the scope closes). Scopes are
 * function-local (labels do not cross functions). */

/* A label stays visible only while its block is on the entry chain: siblings are
 * gone, enclosing blocks are live (goto.lua:17 rejects ::l1:: do ::l1:: end,
 * :77 reuses a name in a sibling block). */
static int label_visible(parser *P, int id) {
    for (int i = 0; i < P->nblkstk; i++) if (P->blkstk[i] == id) return 1;
    return 0;
}

static void p_label(parser *P, const char *name, int line, int at_block_end) {
    /* a label whose block is still on the entry chain is a duplicate, and PUC
     * names the line of the first definition (errors.lua:78, goto.lua:17) */
    for (int i = 0; i < P->nlabel; i++)
        if (!strcmp(P->label[i], name) && label_visible(P, P->lblk[i])) {
            char m[200];
            snprintf(m, sizeof m, "label '%s' already defined on line %d", name, P->lline[i]);
            int svline = P->line;
            P->line = line;
            wb_lv_perr(P, m);
            P->line = svline;
            return;
        }
    if (P->nlabel >= P->clabel) {
        int nc = P->clabel ? P->clabel * 2 : 8;
        P->label = (const char **)realloc(P->label, (size_t)nc * sizeof(char *));
        P->ldep  = (int *)realloc(P->ldep,   (size_t)nc * sizeof(int));
        P->lline = (int *)realloc(P->lline,  (size_t)nc * sizeof(int));
        P->lblk  = (int *)realloc(P->lblk,   (size_t)nc * sizeof(int));
        P->clabel = nc;
    }
    /* `goto l1; local aa; ::l1::` jumps INTO aa's scope: PUC rejects it and
     * names the local (goto.lua: cannot see a local across the jump) */
    /* A label as the last statement of its block is exempt: jumping over a
     * local declaration to the END of the block is legal, the local is already
     * dead there (goto.lua:71 "ok to jump over local dec. to end of block"). */
    for (int i = 0; i < P->ngoto; i++) {
        if (P->gres[i] || strcmp(P->gotol[i], name)) continue;
        /* visible from that goto? same block or an enclosing one. A goto in a
         * sibling block that has closed is not, and must not bind to this label
         * (goto.lua:47 jumps to the label three lines below it, not to :77). */
        if (P->depth > P->gdep[i]) continue;
        if (!at_block_end) {
        for (int j = P->gseq[i]; j < P->nall; j++) {
            /* a local declared after the goto that is STILL in scope here (its
             * block is on the entry chain) is jumped over (goto.lua:25) */
            int live = 0;
            for (int k = 0; k < P->nblkstk; k++) if (P->blkstk[k] == P->allblk[j]) { live = 1; break; }
            if (!live) continue;
            char m[220];
            snprintf(m, sizeof m, "<goto '%s'> at line %d jumps into the scope of local '%s'",
                     name, P->gline[i], P->allname[j]);
            wb_lv_perr(P, m);
            return;
        }
        }
        P->gres[i] = 1;   /* this is the label it reaches: resolve it now */
    }
    P->label[P->nlabel] = name; P->ldep[P->nlabel] = P->depth;
    P->lline[P->nlabel] = line; P->lblk[P->nlabel] = cur_blk(P); P->nlabel++;
}

static void p_goto(parser *P, const char *name) {
    if (P->ngoto >= P->cgoto) {
        int nc = P->cgoto ? P->cgoto * 2 : 8;
        P->gotol = (const char **)realloc(P->gotol, (size_t)nc * sizeof(char *));
        P->gdep  = (int *)realloc(P->gdep,   (size_t)nc * sizeof(int));
        P->gres  = (int *)realloc(P->gres,   (size_t)nc * sizeof(int));
        P->gline = (int *)realloc(P->gline,  (size_t)nc * sizeof(int));
        P->gidx  = (int *)realloc(P->gidx,   (size_t)nc * sizeof(int));
        P->gseq  = (int *)realloc(P->gseq,   (size_t)nc * sizeof(int));
        P->cgoto = nc;
    }
    P->gotol[P->ngoto] = name; P->gdep[P->ngoto] = P->depth; P->gres[P->ngoto] = 0;
    P->gline[P->ngoto] = P->cur.line;
    P->gidx[P->ngoto] = P->nconst;
    P->gseq[P->ngoto] = P->nall;
    for (int i = 0; i < P->nlabel; i++)       /* backward: enclosing/current */
        if (P->ldep[i] <= P->depth && strcmp(P->label[i], name) == 0) {
            P->gres[P->ngoto] = 1; break;
        }
    P->ngoto++;
}

static void p_validate_gotos(parser *P) {     /* resolve forward labels, err */
    for (int i = 0; i < P->ngoto; i++) {
        if (P->gres[i]) continue;
        for (int j = 0; j < P->nlabel; j++)
            if (P->ldep[j] <= P->gdep[i] && strcmp(P->label[j], P->gotol[i]) == 0) {
                P->gres[i] = 1; break;
            }
        if (!P->gres[i]) {
            char msg[200];
            snprintf(msg, sizeof msg, "no visible label '%s' for <goto> at line %d",
                     P->gotol[i], P->gline ? P->gline[i] : 0);
            wb_lv_perr(P, msg);      /* PUC reports "at line", not "near" */
        }
    }
    P->nlabel = P->ngoto = 0;
}

/* A loop body block: `break` is legal while we are inside it. */
static ex *parse_loop_body(parser *P, int untilmask, int *matched) {
    P->loop_depth++;
    ex *b = parse_block(P, matched);
    P->loop_depth--;
    return b;
}

#define U_END    1
#define U_ELSE   2
#define U_ELSEIF 4
#define U_UNTIL  8

/* Parser nesting guard. A few thousand nested parens recurse until the C
 * stack is gone; Lua's own limit is 200, so match it. */
static ex *parse_primary(parser *P) {
    if (P->depth >= WB_LV_MAX_DEPTH) { perr_here(P, "chunk has too many syntax levels"); return NULL; }
    P->depth++;
    ex *e = parse_prefix(P);
    P->depth--;
    return e;
}

static ex *parse_bin(parser *P, int limit);   /* forward decl */
static ex *parse_unary(parser *P) {
    static const int uni[] = { T_NOT, '#', '-', '~', 0 };
    for (int i = 0; uni[i]; i++) {
        if (tok_is(P, uni[i])) {
            int op = P->cur.type;
            int line = P->cur.line;
            wb_lv_next_tok(P);
            /* unary binds LOOSER than ^ (Lua): `-2^2` -> -(2^2) = -4.
             * The operand is parsed at limit 11 so ^ (12) binds inside it
             * but * and friends (<=10) stay out. */
            ex *operand = parse_bin(P, 11);
            if (P->err) return NULL;
            ex *e = espawn(P->pl);
            if (!e) { perr_here(P, "out of AST pool"); return NULL; }
            e->t = N_UNARY; e->op = op; e->e1 = operand; e->line = line;
            return e;
        }
    }
    return parse_primary(P);
}

/* binary operator precedence, from the Lua 5.4 reference manual */
static int binprec(int type) {
    switch (type) {
    case T_OR: return 1;
    case T_AND: return 2;
    case '<': case '>': case T_LE: case T_GE: case T_NE: case T_EQ: return 3;
    case '|': return 4;
    case '~': return 5;
    case '&': return 6;
    case T_SHL: case T_SHR: return 7;
    case T_CONCAT: return 8;
    case '+': case '-': return 9;
    case '*': case '/': case T_IDIV: case '%': return 10;
    case '^': return 12;
    }
    return 0;
}
static int rightassoc(int type) { return type == T_CONCAT || type == '^'; }

static ex *parse_bin_in(parser *P, int limit) {
    ex *lhs = parse_unary(P);
    if (P->err) return lhs;
    for (;;) {
        int op = P->cur.type;
        int pr = binprec(op);
        if (pr == 0 || pr < limit) break;
        int line = P->cur.line;
        wb_lv_next_tok(P);
        int nextlimit = rightassoc(op) ? pr : pr + 1;
        ex *rhs = parse_bin(P, nextlimit);
        if (P->err) return lhs;
        ex *e = espawn(P->pl);
        if (!e) { perr_here(P, "out of AST pool"); return NULL; }
        e->t = (op == T_AND) ? N_AND : (op == T_OR) ? N_OR : N_BINOP;
        e->op = op; e->e1 = lhs; e->e2 = rhs; e->line = line;
        lhs = e;
    }
    return lhs;
}

/* Right-associative operators (`a..a..a`, `a^a^a`) recurse through parse_bin, NOT
 * through parse_primary, so they escaped the nesting guard: a 500-deep concat
 * parsed cleanly where the reference fails. Counted here too. */
static ex *parse_bin(parser *P, int limit) {
    /* a SEPARATE counter from P->depth: parse_primary already charges one unit per
     * nesting level, so charging both made 100 nested braces (legal) fail */
    if (P->bindepth >= WB_LV_MAX_DEPTH) { perr_here(P, "chunk has too many syntax levels"); return NULL; }
    P->bindepth++;
    ex *r = parse_bin_in(P, limit);
    P->bindepth--;
    return r;
}

static ex *parse_expr(parser *P) { return parse_bin(P, 1); }

/* --------------------------------------------------------- expr lists */

static ex **parse_explist(parser *P, int *n) {
    ex **v = NULL; int nv = 0, cap = 0;
    for (;;) {
        if (nv >= cap) { cap = cap ? cap * 2 : 4; v = (ex **)realloc(v, (size_t)cap * sizeof(*v)); }
        v[nv++] = parse_expr(P);
        if (P->err) { free(v); *n = 0; return NULL; }
        if (tok_is(P, ',')) { wb_lv_next_tok(P); continue; }
        break;
    }
    *n = nv;
    return v;
}

/* ------------------------------------------------------------ tables */

static ex *parse_table(parser *P) {
    int line = P->cur.line;
    wb_lv_next_tok(P);                       /* '{' */
    ex *t = espawn(P->pl);
    if (!t) { perr_here(P, "out of AST pool"); return NULL; }
    t->t = N_TABLE; t->line = line;
    ex **vals = NULL, **keys = NULL; int nv = 0, cap = 0;
    while (!tok_is(P, '}')) {
        if (tok_is(P, T_EOF)) { perr_here(P, "'}' expected"); break; }
        ex *key = NULL, *val;
        if (tok_is(P, '[')) {
            wb_lv_next_tok(P);
            key = parse_expr(P);
            if (P->err) break;
            expect(P, ']', "']' expected");
            expect(P, '=', "'=' expected");
            val = parse_expr(P);
        } else if (tok_is(P, T_NAME)) {
            /* lookahead for `name = value` */
            size_t save_p = P->p; tok save_cur = P->cur; int save_line = P->line;
            const char *nm = P->cur.str;
            wb_lv_next_tok(P);
            if (tok_is(P, '=')) {
                wb_lv_next_tok(P);
                key = espawn(P->pl);
                if (key) { key->t = N_STR; key->str = nm; key->slen = strlen(nm); }
                val = parse_expr(P);
            } else {
                /* not a keyed field: rewind and parse as a positional expr */
                P->p = save_p; P->cur = save_cur; P->line = save_line;
                val = parse_expr(P);
            }
        } else {
            val = parse_expr(P);
        }
        if (P->err) break;
        if (nv >= cap) {
            cap = cap ? cap * 2 : 8;
            vals = (ex **)realloc(vals, (size_t)cap * sizeof(*vals));
            keys = (ex **)realloc(keys, (size_t)cap * sizeof(*keys));
        }
        vals[nv] = val; keys[nv] = key; nv++;
        if (tok_is(P, ',') || tok_is(P, ';')) wb_lv_next_tok(P);
    }
    if (!P->err) expect(P, '}', "'}' expected");
    t->list = vals; t->keys = keys; t->nlist = nv;
    return t;
}

/* ------------------------------------------------------- function def */

/* debug.getinfo(f, "L").activelines: the lines inside `f` that carry code.
 * PUC builds it from the bytecode's line table; Wua walks the AST instead, so
 * every node's line counts (statements and expressions), nested function
 * bodies do not (they have their own table), and the closing 'end' is where
 * the implicit RETURN sits. */
static void al_add(parser *P, int line, int **v, int *n, int *cap) {
    if (line <= 0) return;
    for (int i = 0; i < *n; i++) if ((*v)[i] == line) return;
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 8;
        int *nv = (int *)wb_lv_arena_alloc(P->L, (size_t)nc * sizeof(int));
        if (*v) memcpy(nv, *v, (size_t)(*n) * sizeof(int));
        *v = nv; *cap = nc;
    }
    (*v)[(*n)++] = line;
}

static void al_walk(parser *P, ex *e, int **v, int *n, int *cap) {
    if (!e) return;
    /* only STATEMENT containers are followed: some nodes keep ints in their
     * e-slots (N_FORIN stores its expression COUNT in e4), and expressions
     * share their statement's line anyway */
    switch (e->t) {
    /* a function definition is active on the line its body CLOSES, which is
     * where Lua reports it (db.lua counts the nested `end`) */
    case N_LOCALFUNC: if (e->e1) al_add(P, e->e1->endline, v, n, cap); return;
    case N_FUNCSTAT:  if (e->e2) al_add(P, e->e2->endline, v, n, cap); return;
    case N_FUNC: return;                                   /* own table */
    case N_BLOCK:
        for (int i = 0; i < e->nlist; i++) al_walk(P, e->list[i], v, n, cap);
        return;
    case N_IF:
        al_add(P, e->line, v, n, cap);
        al_walk(P, e->e2, v, n, cap);
        al_walk(P, e->e3, v, n, cap);
        for (int i = 1; i < e->nlist; i += 2) al_walk(P, e->list[i], v, n, cap);
        return;
    /* `do ... end` has NO instruction of its own, so its line is not active -- the
     * reference's activelines for a function with a bare do-block skip it
     * (measured: ours had 12 where the reference has none; db.lua:222 is exactly
     * "no extra lines"). A while/repeat DO test on their line. */
    case N_DO:
        al_walk(P, e->e2 ? e->e2 : e->e1, v, n, cap);
        return;
    case N_WHILE: case N_REPEAT:
        al_add(P, e->line, v, n, cap);
        al_walk(P, e->e2 ? e->e2 : e->e1, v, n, cap);
        return;
    case N_FORNUM: case N_FORIN:
        al_add(P, e->line, v, n, cap);
        al_walk(P, e->t == N_FORNUM ? e->e4 : e->e1, v, n, cap);
        return;
    default:
        al_add(P, e->line, v, n, cap);
        return;
    }
}

/* ---- upvalue discovery ---------------------------------------------------
 * A name reference is resolved as it is parsed: bound by a local of THIS
 * function (nothing to do), bound by a local of an enclosing one (an upvalue
 * here and in every function in between, as PUC propagates it), or unbound
 * (a global, reached through _ENV, which becomes an upvalue too). The order is
 * first use, which is the order Lua reports from debug.getupvalue.
 */
/* The declaration id a NAME resolves to right now: the newest scoped local with
 * that name, or -1 for a global. Scans backwards because a later declaration in
 * the same block shadows an earlier one (and both keep their own id). */
static int sc_decl(parser *P, const char *nm) {
    for (int i = P->nsc - 1; i >= 0; i--)
        if (!strcmp(P->scname[i], nm)) return P->scdecl[i];
    return -1;
}

static void up_add(parser *P, int f, const char *nm, int decl) {
    if (f < 0 || f >= P->nups) return;
    struct uplist *u = &P->ups[f];
    for (int i = 0; i < u->n; i++) if (!strcmp(u->names[i], nm)) return;
    /* PUC's MAXUPVAL: a function may capture at most 255 upvalues
     * (errors.lua:667-687 builds 256 and requires "too many upvalues"). */
    if (u->n >= 255) {
        char m[128];
        snprintf(m, sizeof m, "too many upvalues (limit is 255) in function at line %d",
                 (f < P->cufline && P->ufline[f] > 0) ? P->ufline[f] : P->cur.line);
        perr_here(P, m);
        return;
    }
    if (u->n >= u->cap) {
        int nc = u->cap ? u->cap * 2 : 4;
        const char **nv = (const char **)realloc(u->names, (size_t)nc * sizeof(*nv));
        int *nd = (int *)realloc(u->decl, (size_t)nc * sizeof(*nd));
        if (!nv || !nd) return;
        u->names = nv; u->decl = nd; u->cap = nc;
    }
    u->names[u->n] = nm; u->decl[u->n] = decl; u->n++;
}

static void note_name(parser *P, const char *nm) {
    int owner = -1, decl = -1;
    for (int i = P->nsc - 1; i >= 0; i--)
        if (!strcmp(P->scname[i], nm)) { owner = P->scfn[i]; decl = P->scdecl[i]; break; }
    if (owner == P->fnid) return;                       /* a local of this one */
    if (owner < 0) {                                    /* unbound: a global */
        for (int f = 0; f <= P->fnid; f++) up_add(P, f, "_ENV", -1);
        return;
    }
    for (int f = owner + 1; f <= P->fnid; f++) up_add(P, f, nm, decl);
}

static ex *parse_funcbody(parser *P, const char *name, int is_method) {
    int line = P->cur.line;
    ex *f = espawn(P->pl);
    if (!f) { perr_here(P, "out of AST pool"); return NULL; }
    f->t = N_FUNC; f->name = name; f->line = line; f->is_method = is_method;
    if (P->nups >= P->cups) {
        int nc = P->cups ? P->cups * 2 : 8;
        struct uplist *nv = (struct uplist *)realloc(P->ups, (size_t)nc * sizeof(*nv));
        if (nv) { P->ups = nv; memset(P->ups + P->cups, 0, (size_t)(nc - P->cups) * sizeof(*nv)); P->cups = nc; }
    }
    int myfn = P->nups < P->cups ? P->nups++ : -1;
    if (myfn >= 0) {                      /* remember where this function starts */
        if (myfn >= P->cufline) {
            int nc = P->cufline ? P->cufline * 2 : 8;
            int *nl2 = (int *)realloc(P->ufline, (size_t)nc * sizeof(*nl2));
            if (nl2) { P->ufline = nl2; P->cufline = nc; }
        }
        if (myfn < P->cufline) P->ufline[myfn] = line;
    }
    int save_fnid = P->fnid;
    if (myfn >= 0) P->fnid = myfn;
    expect(P, '(', "'(' expected");
    const char **params = NULL; int np = 0, cap = 0;
    if (is_method) {
        /* the implicit `self` parameter */
        params = (const char **)wb_lv_arena_alloc(P->L, sizeof(char *));
        params[np++] = wb_lv_intern(P->L, "self", 4);
    }
    if (!tok_is(P, ')')) {
        for (;;) {
            if (tok_is(P, T_DOTS)) {
                f->op = 1;                      /* has varargs */
                wb_lv_next_tok(P);
                break;
            }
            if (!tok_is(P, T_NAME)) { perr_here(P, "parameter name expected"); break; }
            if (np >= cap) {
                const char **np2 = (const char **)wb_lv_arena_alloc(P->L, (size_t)(cap ? cap * 2 : 8) * sizeof(char *));
                memcpy(np2, params, (size_t)np * sizeof(char *));
                params = np2; cap = cap ? cap * 2 : 8;
            }
            params[np++] = P->cur.str;
            wb_lv_next_tok(P);
            if (tok_is(P, ',')) { wb_lv_next_tok(P); continue; }
            break;
        }
    }
    expect(P, ')', "')' expected");
    f->names = params; f->nlist = np;
    int save_nsc = P->nsc;
    /* Parameters are declarations like any other: keep their ids so the runtime
     * can bind a cell per parameter (step 2b). */
    f->pdecl = np ? (int *)wb_lv_arena_alloc(P->L, (size_t)np * sizeof(int)) : NULL;
    for (int i = 0; i < np; i++) {
        scope_push(P, params[i]);
        if (f->pdecl) f->pdecl[i] = P->scdecl[P->nsc - 1];
        { int d = f->pdecl ? f->pdecl[i] : -1;
          if (d >= 0 && d < P->cdeclnode && P->declnode) P->declnode[d] = f; }
    }
    /* labels/gotos are function-local: save the enclosing scope, give this
     * function a fresh one, and validate+free it when the body closes */
    const char **sL = P->label; int *sD = P->ldep; int *sLL = P->lline; int *sBK = P->lblk; int sN = P->nlabel, sC = P->clabel;
    const char **sG = P->gotol; int *sGD = P->gdep; int *sGR = P->gres; int sGN = P->ngoto, sGC = P->cgoto;
    /* every parallel array must be swapped out, not just the first three: the
     * function body writes them at indices up to its own capacity, and after
     * restoring only some of them the outer capacity no longer matches the
     * array that is actually there -- an out-of-bounds write that surfaces much
     * later as STATUS_HEAP_CORRUPTION inside an unrelated realloc. */
    int *sGL = P->gline; int *sGI = P->gidx; int *sGS = P->gseq;
    P->label = NULL; P->ldep = NULL; P->lline = NULL; P->lblk = NULL; P->nlabel = P->clabel = 0;
    P->gotol = NULL; P->gdep = NULL; P->gres = NULL; P->ngoto = P->cgoto = 0;
    P->gline = NULL; P->gidx = NULL; P->gseq = NULL;
    int m = 0;
    f->e1 = parse_block(P, &m);
    if (!(m & U_END)) perr_here(P, "'end' expected");
    f->endline = P->endline;       /* line of the closing 'end' */
    {   /* activelines: every line with code, plus the implicit RETURN's line */
        int *v = NULL, n = 0, cap = 0;
        al_walk(P, f->e1, &v, &n, &cap);
        al_add(P, f->endline, &v, &n, &cap);
        /* An empty body has exactly ONE active line -- the closing one, where the
         * implicit RETURN sits. Adding the definition line as well gave
         * `function (a, b)\nend` two lines where PUC reports one (db.lua:245). */
        f->activelines = v; f->nactivelines = n;
    }
    p_validate_gotos(P);
    free(P->label); free(P->ldep); free(P->lline); free(P->lblk); free(P->gotol); free(P->gdep); free(P->gres);
    free(P->gline); free(P->gidx); free(P->gseq);
    P->label = sL; P->ldep = sD; P->lline = sLL; P->lblk = sBK; P->nlabel = sN; P->clabel = sC;
    P->gotol = sG; P->gdep = sGD; P->gres = sGR; P->ngoto = sGN; P->cgoto = sGC;
    P->gline = sGL; P->gidx = sGI; P->gseq = sGS;
    P->nsc = save_nsc;                 /* the parameters go out of scope */
    P->fnid = save_fnid;
    if (myfn >= 0) {                   /* the body's upvalues belong to f */
        struct uplist *u = &P->ups[myfn];
        f->nup = u->n;
        f->upname = u->n ? (const char **)wb_lv_arena_alloc(P->L, (size_t)u->n * sizeof(char *)) : NULL;
        f->updecl = u->n ? (int *)wb_lv_arena_alloc(P->L, (size_t)u->n * sizeof(int)) : NULL;
        for (int i = 0; i < u->n; i++) { ((const char **)f->upname)[i] = u->names[i]; f->updecl[i] = u->decl[i]; }
        free(u->names); free(u->decl); u->names = NULL; u->decl = NULL; u->n = u->cap = 0;
    }
    return f;
}

/* --------------------------------------------------------- simple exp */

static ex *parse_simple(parser *P) {
    int line = P->cur.line;
    switch (P->cur.type) {
    case T_INT: { ex *e = espawn(P->pl); if(!e){wb_lv_perr(P,"pool");return NULL;} e->t=N_INT; e->i=P->cur.i; wb_lv_next_tok(P); e->line=line; return e; }
    case T_NUM: { ex *e = espawn(P->pl); if(!e){wb_lv_perr(P,"pool");return NULL;} e->t=N_NUM; e->num=P->cur.num; wb_lv_next_tok(P); e->line=line; return e; }
    case T_STR: { ex *e = espawn(P->pl); if(!e){wb_lv_perr(P,"pool");return NULL;} e->t=N_STR; e->str=P->cur.str; e->slen=P->cur.slen; wb_lv_next_tok(P); e->line=line; return e; }
    case T_NIL: { ex *e = espawn(P->pl); if(!e){wb_lv_perr(P,"pool");return NULL;} e->t=N_NIL; wb_lv_next_tok(P); e->line=line; return e; }
    case T_TRUE: { ex *e = espawn(P->pl); if(!e){wb_lv_perr(P,"pool");return NULL;} e->t=N_TRUE; wb_lv_next_tok(P); e->line=line; return e; }
    case T_FALSE: { ex *e = espawn(P->pl); if(!e){wb_lv_perr(P,"pool");return NULL;} e->t=N_FALSE; wb_lv_next_tok(P); e->line=line; return e; }
    case T_DOTS: { ex *e = espawn(P->pl); if(!e){wb_lv_perr(P,"pool");return NULL;} e->t=N_VARARG; wb_lv_next_tok(P); e->line=line; return e; }
    case T_FUNCTION: {
        wb_lv_next_tok(P);
        return parse_funcbody(P, NULL, 0);
    }
    case '{': return parse_table(P);
    default: return NULL;   /* not a simple expression */
    }
}

static ex *parse_prefix(parser *P) {
    ex *e;
    int line = P->cur.line;
    if (tok_is(P, '(')) {
        wb_lv_next_tok(P);
        e = parse_expr(P);
        if (P->err) return NULL;
        expect(P, ')', "')' expected");
        /* parenthesised: truncates multiple results to one -- but it is still
         * a prefix expression, so .field / () / :method suffixes apply */
        ex *p = espawn(P->pl);
        if (p) { p->t = N_PAREN; p->e1 = e; p->line = line; }
        e = p ? p : e;
    } else if (tok_is(P, T_NAME)) {
        e = espawn(P->pl);
        if (!e) { perr_here(P, "out of AST pool"); return NULL; }
        e->t = N_NAME; e->name = P->cur.str; e->line = line;
        /* The declaration this name resolves to, recorded at parse time. -1 means
         * "not a local": a global, resolved through _ENV at runtime as before.
         * Nothing reads this yet -- it is the identity a cell will be keyed by
         * (docs/plan-variable-cells.md step 2), indexed by DECLARATION because one
         * block may declare the same name twice. */
        e->i = sc_decl(P, e->name);
        if (getenv("WUA_DECLDUMP"))
            fprintf(stderr, "DECL %s:%d '%s' -> %d\n", P->L->chunkname ? P->L->chunkname : "?",
                    line, e->name, (int)e->i);
        note_name(P, e->name);
        wb_lv_next_tok(P);
    } else {
        e = parse_simple(P);
        if (!e && !P->err) {
            char tb[96]; const char *tx = tok_text(P, tb, sizeof tb);
            char full[200];
            snprintf(full, sizeof full, "unexpected symbol near %s", tx);
            wb_lv_perr_plain(P, full);       /* tx already carries PUC's quoting */
        }
        return e;
    }
    /* suffixes */
    for (;;) {
        if (tok_is(P, '.')) {
            wb_lv_next_tok(P);
            if (!tok_is(P, T_NAME)) { perr_here(P, "field name expected"); return e; }
            ex *n = espawn(P->pl);
            ex *k = espawn(P->pl);
            if (!n || !k) { perr_here(P, "out of AST pool"); return NULL; }
            k->t = N_STR; k->str = P->cur.str; k->slen = strlen(P->cur.str);
            n->t = N_INDEX; n->e1 = e; n->e2 = k; n->line = P->cur.line;
            wb_lv_next_tok(P);
            e = n;
        } else if (tok_is(P, '[')) {
            /* The node's line is the line the CONSTRUCT starts on -- the '[' -- not
             * the lexer's position after `]` has been consumed: taking it afterwards
             * gave `b[1]` the line of whatever followed, which for an expression that
             * ended a statement was the NEXT statement's line, and at end of chunk a
             * line past the end of the source (measured: a 3-line chunk produced
             * N_INDEX nodes on lines 3 and 4; db.lua's trace compares these). */
            int lbline = P->cur.line;
            wb_lv_next_tok(P);
            ex *idx = parse_expr(P);
            if (P->err) return e;
            expect(P, ']', "']' expected");
            ex *n = espawn(P->pl);
            if (!n) { perr_here(P, "out of AST pool"); return NULL; }
            n->t = N_INDEX; n->e1 = e; n->e2 = idx; n->line = lbline;
            e = n;
        } else if (tok_is(P, ':')) {
            wb_lv_next_tok(P);
            if (!tok_is(P, T_NAME)) { perr_here(P, "method name expected"); return e; }
            const char *mname = P->cur.str;
            int mname_line = P->cur.line;
            wb_lv_next_tok(P);
            ex *call = espawn(P->pl);
            ex *mkey = espawn(P->pl);
            ex *base = espawn(P->pl);
            if (!call || !mkey || !base) { perr_here(P, "out of AST pool"); return NULL; }
            mkey->t = N_STR; mkey->str = mname; mkey->slen = strlen(mname);
            base->t = N_INDEX; base->e1 = e; base->e2 = mkey; base->line = mname_line;
            call->t = N_METHOD; call->e1 = base; call->is_method = 1; call->line = P->cur.line;
            /* arguments */
            if (tok_is(P, '(')) {
                wb_lv_next_tok(P);
                if (tok_is(P, ')')) { call->nlist = 0; call->list = NULL; wb_lv_next_tok(P); }
                else {
                    int n = 0; call->list = parse_explist(P, &n); call->nlist = n;
                    /* PUC's register budget: a call with more than ~250 arguments cannot
                     * be compiled ("function or expression needs too many registers",
                     * errors.lua:661 uses 260). */
                    if (n > 250) perr_here(P, "function or expression needs too many registers");
                    if (!P->err) expect(P, ')', "')' expected");
                }
            } else if (tok_is(P, '{')) {
                call->list = (ex **)wb_lv_arena_alloc(P->L, sizeof(ex *));
                call->list[0] = parse_table(P); call->nlist = 1;
            } else if (tok_is(P, T_STR)) {
                call->list = (ex **)wb_lv_arena_alloc(P->L, sizeof(ex *));
                ex *s = espawn(P->pl);
                if (s) { s->t = N_STR; s->str = P->cur.str; s->slen = P->cur.slen; }
                call->list[0] = s; call->nlist = 1; wb_lv_next_tok(P);
            } else perr_here(P, "arguments expected");
            e = call;
        } else if (tok_is(P, '(') || tok_is(P, '{') || tok_is(P, T_STR)) {
            ex *call = espawn(P->pl);
            if (!call) { perr_here(P, "out of AST pool"); return NULL; }
            call->t = N_CALL; call->e1 = e; call->line = P->cur.line;
            if (tok_is(P, '(')) {
                wb_lv_next_tok(P);
                if (tok_is(P, ')')) { call->nlist = 0; call->list = NULL; wb_lv_next_tok(P); }
                else {
                    int n = 0; call->list = parse_explist(P, &n); call->nlist = n;
                    /* PUC's register budget: a call with more than ~250 arguments cannot
                     * be compiled ("function or expression needs too many registers",
                     * errors.lua:661 uses 260). */
                    if (n > 250) perr_here(P, "function or expression needs too many registers");
                    if (!P->err) expect(P, ')', "')' expected");
                }
            } else if (tok_is(P, '{')) {
                call->list = (ex **)wb_lv_arena_alloc(P->L, sizeof(ex *));
                call->list[0] = parse_table(P); call->nlist = 1;
            } else {
                ex *s = espawn(P->pl);
                if (s) { s->t = N_STR; s->str = P->cur.str; s->slen = P->cur.slen; }
                call->list = (ex **)wb_lv_arena_alloc(P->L, sizeof(ex *));
                call->list[0] = s; call->nlist = 1; wb_lv_next_tok(P);
            }
            e = call;
        } else break;
    }
    return e;
}

/* ----------------------------------------------------------- statements */

static ex *parse_stmt(parser *P) {
    int line = P->cur.line;
    ex *s = espawn(P->pl);
    if (!s) { perr_here(P, "out of AST pool"); return NULL; }
    s->line = line;

    switch (P->cur.type) {
    case ';': wb_lv_next_tok(P); s->t = N_BLOCK; s->nlist = 0; return s;

    case T_BREAK:
        wb_lv_next_tok(P);
        if (P->loop_depth == 0) {
            char bm[80];
            snprintf(bm, sizeof bm, "break outside loop at line %d", s->line);
            wb_lv_perr(P, bm);
        }
        s->t = N_BREAK;
        return s;

    case T_GOTO:
        wb_lv_next_tok(P);
        if (!tok_is(P, T_NAME)) { perr_here(P, "label name expected"); return s; }
        s->t = N_GOTO; s->label = P->cur.str;
        p_goto(P, s->label);
        wb_lv_next_tok(P);
        return s;

    case T_DBCOLON: {
        wb_lv_next_tok(P);
        if (!tok_is(P, T_NAME)) { perr_here(P, "label name expected"); return s; }
        s->t = N_LABEL; s->label = P->cur.str;
        const char *lab = P->cur.str; int labline = s->line;
        wb_lv_next_tok(P);
        expect(P, T_DBCOLON, "'::' expected");
        /* only now is the text after the label visible: a label that closes its
         * block may be jumped to over a local declaration */
        while (tok_is(P, ';')) wb_lv_next_tok(P);   /* `::l1::;;` still closes it */
        /* 'until' is NOT a clean block end: its condition still sees the body's
         * locals, so a label just before it can be jumped into (goto.lua:35). */
        p_label(P, lab, labline, tok_is(P, T_END) || tok_is(P, T_EOF));
        return s;
    }

    case T_DO:
        wb_lv_next_tok(P);
        s->t = N_DO;
        { int m = 0; s->e1 = parse_block(P, &m); if (!(m & U_END)) perr_here(P, "'end' expected"); }
        return s;

    case T_WHILE:
        wb_lv_next_tok(P);
        s->t = N_WHILE;
        s->e1 = parse_expr(P);
        if (P->err) return s;
        expect(P, T_DO, "'do' expected");
        { int m = 0; s->e2 = parse_loop_body(P, U_END, &m); if (!(m & U_END)) perr_here(P, "'end' expected"); }
        s->endline = P->endline;      /* the closing 'end': the line the hook reports
                                       * after the last failed test */
        return s;

    case T_REPEAT:
        wb_lv_next_tok(P);
        s->t = N_REPEAT;
        { int m = 0; s->e2 = parse_loop_body(P, U_UNTIL, &m); if (!(m & U_UNTIL)) perr_here(P, "'until' expected"); }
        s->e1 = parse_expr(P);
        return s;

    case T_IF: {
        wb_lv_next_tok(P);
        s->t = N_IF;
        s->e1 = parse_expr(P);
        if (P->err) return s;
        /* PUC attributes the IF instruction to the condition's line: the trace
         * starts at the condition, not at the 'if' keyword (db.lua's traces) */
        if (s->e1) s->line = s->e1->line;
        int thenline = P->cur.line;           /* the 'then' token's line */
        expect(P, T_THEN, "'then' expected");
        int m = 0;
        s->e2 = parse_block(P, &m);
        if (s->e2) { s->e2->line = thenline; s->e2->op = 1; }   /* jump target: trace it */
        /* chain elseif/else into a list: e3 = else block, list = elseif pairs */
        ex **branches = NULL; int nb = 0, cap = 0;
        while (m & U_ELSEIF) {
            int elseifline = P->cur.line;
            wb_lv_next_tok(P);               /* consume 'elseif' */
            ex *cond = parse_expr(P);
            if (P->err) break;
            expect(P, T_THEN, "'then' expected");
            int m2 = 0;
            ex *body = parse_block(P, &m2);
            if (body) { body->line = elseifline; body->op = 1; }
            if (nb >= cap) { cap = cap ? cap * 2 : 4; branches = (ex **)realloc(branches, (size_t)cap * 2 * sizeof(ex *)); }
            branches[nb * 2] = cond; branches[nb * 2 + 1] = body; nb++;
            m = m2;
        }
        if (m & U_ELSE) {
            /* parse_block already consumed the 'else' */
            int m3 = 0;
            int elsline = s->e2 ? s->e2->endline : 0;
            s->e3 = parse_block(P, &m3);
            if (s->e3) { s->e3->line = s->e3->line; s->e3->op = 1; }
            m = m3;
        }
        if (!(m & U_END)) perr_here(P, "'end' expected");
        s->endline = P->endline;      /* line of the closing 'end': the jump
                                       * target PUC's line hook reports after the
                                       * taken branch (db.lua's {2,3,4,7}) */
        s->list = branches; s->nlist = nb;
        return s;
    }

    case T_FOR: {
        wb_lv_next_tok(P);
        if (!tok_is(P, T_NAME)) { perr_here(P, "<name> expected"); return s; }
        const char *v1 = P->cur.str;
        wb_lv_next_tok(P);
        if (tok_is(P, '=')) {
            wb_lv_next_tok(P);
            s->t = N_FORNUM;
            s->names = (const char **)wb_lv_arena_alloc(P->L, 2 * sizeof(char *));
            s->names[0] = v1;
            s->e1 = parse_expr(P);
            if (P->err) return s;
            expect(P, ',', "',' expected");
            s->e2 = parse_expr(P);
            if (P->err) return s;
            if (tok_is(P, ',')) { wb_lv_next_tok(P); s->e3 = parse_expr(P); }
            expect(P, T_DO, "'do' expected");
            /* The control variable is in scope only in the body: declare it just
             * before the body and drop it after, keeping its id (step 2b). */
            int save_var = P->nsc;
            scope_push(P, v1);
            s->pdecl = (int *)wb_lv_arena_alloc(P->L, sizeof(int));
            if (s->pdecl) s->pdecl[0] = P->scdecl[P->nsc - 1];
            if (s->pdecl && s->pdecl[0] >= 0 && s->pdecl[0] < P->cdeclnode && P->declnode) P->declnode[s->pdecl[0]] = s;
            int m = 0; s->e4 = parse_loop_body(P, U_END, &m);
            s->endline = P->endline;      /* the `end`: the line the hook reports when the
                                          * loop exits normally (db.lua:178,183) */
            P->nsc = save_var;
            if (!(m & U_END)) perr_here(P, "'end' expected");
            return s;
        }
        /* generic for */
        s->t = N_FORIN;
        const char **names = (const char **)wb_lv_arena_alloc(P->L, 8 * sizeof(char *));
        names[0] = v1; int nn = 1;
        while (tok_is(P, ',')) {
            wb_lv_next_tok(P);
            if (!tok_is(P, T_NAME)) { perr_here(P, "<name> expected"); return s; }
            names[nn++] = P->cur.str;
            wb_lv_next_tok(P);
        }
        s->names = names; s->nlist = nn;      /* loop-variable count */
        expect(P, T_IN, "'in' expected");
        int n = 0;
        s->list = parse_explist(P, &n);
        s->e4 = (ex *)(intptr_t)n;           /* expression-list count */
        if (P->err) return s;
        expect(P, T_DO, "'do' expected");
        int save_vars = P->nsc;
        s->pdecl = (int *)wb_lv_arena_alloc(P->L, (size_t)nn * sizeof(int));
        for (int i = 0; i < nn; i++) {
            scope_push(P, names[i]);
            if (s->pdecl) s->pdecl[i] = P->scdecl[P->nsc - 1];
            if (s->pdecl && s->pdecl[i] >= 0 && s->pdecl[i] < P->cdeclnode && P->declnode) P->declnode[s->pdecl[i]] = s;
        }
        int m = 0; s->e1 = parse_loop_body(P, U_END, &m);   /* the loop body */
        s->endline = P->endline;          /* the `end` line, as above */
        P->nsc = save_vars;
        if (!(m & U_END)) perr_here(P, "'end' expected");
        return s;
    }

    case T_FUNCTION: {
        wb_lv_next_tok(P);
        if (!tok_is(P, T_NAME)) { perr_here(P, "function name expected"); return s; }
        const char *base = P->cur.str;
        /* `function foo() end` assigns to the name, so a <const> local is the
         * same compile-time error as `foo = ...` (locals.lua:192-193). */
        if (const_local(P, base)) {
            char cbuf[160];
            snprintf(cbuf, sizeof cbuf, "attempt to assign to const variable '%s'", base);
            perr_here(P, cbuf);
            return s;
        }
        wb_lv_next_tok(P);
        ex *base_node = espawn(P->pl);
        if (base_node) { base_node->t = N_NAME; base_node->name = base; base_node->line = line; }
        const char **fields = NULL; int nf = 0, cap = 0;
        int is_method = 0;
        while (tok_is(P, '.')) {
            wb_lv_next_tok(P);
            if (!tok_is(P, T_NAME)) { perr_here(P, "field name expected"); return s; }
            if (nf >= cap) {
                const char **nf2 = (const char **)wb_lv_arena_alloc(P->L, (size_t)(cap ? cap * 2 : 4) * sizeof(char *));
                memcpy(nf2, fields, (size_t)nf * sizeof(char *));
                fields = nf2; cap = cap ? cap * 2 : 4;
            }
            fields[nf++] = P->cur.str;
            wb_lv_next_tok(P);
        }
        if (tok_is(P, ':')) {
            wb_lv_next_tok(P);
            if (!tok_is(P, T_NAME)) { perr_here(P, "method name expected"); return s; }
            if (nf >= cap) {
                const char **nf2 = (const char **)wb_lv_arena_alloc(P->L, (size_t)(cap ? cap * 2 : 4) * sizeof(char *));
                memcpy(nf2, fields, (size_t)nf * sizeof(char *));
                fields = nf2; cap = cap ? cap * 2 : 4;
            }
            fields[nf++] = P->cur.str;
            is_method = 1;
            wb_lv_next_tok(P);
        }
        s->t = N_FUNCSTAT;
        s->e1 = base_node;
        s->names = fields; s->nlist = nf;
        s->name = (nf > 0) ? fields[nf - 1] : base;
        s->op = is_method;
        s->e2 = parse_funcbody(P, s->name, is_method);
        return s;
    }

    case T_LOCAL: {
        wb_lv_next_tok(P);
        if (tok_is(P, T_FUNCTION)) {
            wb_lv_next_tok(P);
            if (!tok_is(P, T_NAME)) { perr_here(P, "function name expected"); return s; }
            s->t = N_LOCALFUNC;
            s->name = P->cur.str;
            wb_lv_next_tok(P);               /* consume the name */
            /* The name is in scope INSIDE the body (that is what makes
             * `local function f() ... f() ... end` recursive), so declare it
             * before parsing the body, and keep its id. */
            scope_push(P, s->name);
            s->i = P->scdecl[P->nsc - 1];
            ex *body = parse_funcbody(P, s->name, 0);
            s->e1 = body;
            return s;
        }
        /* Lua allows up to 200 locals in one declaration; the old fixed
         * 8-name array silently DROPPED the rest (calls.lua:415 declares 200
         * and every name past the eighth became an undeclared global). */
        int ncap = 8;
        const char **names = (const char **)wb_lv_arena_alloc(P->L, (size_t)ncap * sizeof(char *));
        int *attrs = (int *)wb_lv_arena_alloc(P->L, (size_t)ncap * sizeof(int));
        int nn = 0;
        for (;;) {
            if (!tok_is(P, T_NAME)) { perr_here(P, "name expected"); break; }
            if (nn >= ncap) {
                int nc = ncap * 2;
                const char **n2 = (const char **)wb_lv_arena_alloc(P->L, (size_t)nc * sizeof(char *));
                int *a2 = (int *)wb_lv_arena_alloc(P->L, (size_t)nc * sizeof(int));
                if (n2 && a2) {
                    memcpy(n2, names, (size_t)nn * sizeof(*n2));
                    memcpy(a2, attrs, (size_t)nn * sizeof(*a2));
                    names = n2; attrs = a2; ncap = nc;
                }
            }
            { names[nn] = P->cur.str; attrs[nn] = 0; nn++; }
            wb_lv_next_tok(P);
            /* 5.4 attributes: <const> is enforced; <close> is accepted */
            if (tok_is(P, '<')) {
                wb_lv_next_tok(P);
                if (tok_is(P, T_NAME)) {
                    /* Lua 5.4 knows exactly two attributes; any other name is a
                     * compile error, not a silently accepted annotation
                     * (constructs.lua: checkload("local x <XXX> = 10",
                     * "unknown attribute 'XXX'")). */
                    if (!strcmp(P->cur.str, "const")) attrs[nn - 1] |= 1;
                    else if (!strcmp(P->cur.str, "close")) attrs[nn - 1] |= 2;
                    else { char abuf[128];
                           snprintf(abuf, sizeof abuf, "unknown attribute '%s'", P->cur.str);
                           perr_here(P, abuf); }
                    wb_lv_next_tok(P);
                }
                expect(P, '>', "'>' expected");
            }
            if (tok_is(P, ',')) { wb_lv_next_tok(P); continue; }
            break;
        }
        s->updecl = nn ? (int *)wb_lv_arena_alloc(P->L, (size_t)nn * sizeof(int)) : NULL;
        for (int i = 0; i < nn; i++) {
            int d = push_local(P, names[i], attrs[i]);
            if (s->updecl) s->updecl[i] = d;
        }
        for (int i = 0; i < nn; i++) {
            int d = s->updecl ? s->updecl[i] : -1;
            if (d >= 0 && d < P->cdeclnode && P->declnode) P->declnode[d] = s;
        }
        s->e3 = (ex *)(intptr_t)attrs;   /* per-name attribute flags */
        s->t = N_LOCAL;
        s->names = names; s->nlist = nn;      /* name count lives in nlist */
        if (tok_is(P, '=')) {
            wb_lv_next_tok(P);
            int n = 0;
            s->keys = parse_explist(P, &n);   /* values live in keys */
            s->e4 = (ex *)(intptr_t)n;        /* value count */
            s->op = 1;                        /* has initialisers */
        }
        return s;
    }

    case T_RETURN: {
        wb_lv_next_tok(P);
        s->t = N_RETURN;
        if (!tok_is(P, T_END) && !tok_is(P, T_EOF) && !tok_is(P, ';') &&
            !tok_is(P, T_ELSE) && !tok_is(P, T_ELSEIF) && !tok_is(P, T_UNTIL)) {
            int n = 0;
            s->list = parse_explist(P, &n);
            s->nlist = n;
        }
        if (tok_is(P, ';')) wb_lv_next_tok(P);
        /* `return` is the LAST statement of a block: anything but a block end
         * here is a syntax error (errors.lua:58 `return;;`). */
        if (!tok_is(P, T_END) && !tok_is(P, T_EOF) && !tok_is(P, T_ELSE) &&
            !tok_is(P, T_ELSEIF) && !tok_is(P, T_UNTIL))
            perr_here(P, "unexpected symbol");
        return s;
    }

    default: break;
    }

    /* assignment or expression statement. PUC's statement parser reaches an
     * expression through suffixedexp, which requires a NAME: a chunk that is just
     * `1.000` or `'aa'` is "unexpected symbol" AT that token, not a failure at EOF
     * (errors.lua:609-620 checks the exact wording). */
    if (!tok_is(P, T_NAME) && !tok_is(P, '(')) {
        /* '(' is allowed: a parenthesised call is a legal statement
         * (`(function() end)()`, every conformance file uses it). A numeral or a
         * string is not -- PUC's primaryexp rejects those outright. */
        perr_here(P, "unexpected symbol");
        s->t = N_CALL; s->e1 = NULL;
        return s;
    }
    ex *e = parse_prefix(P);
    if (P->err) { s->t = N_CALL; s->e1 = e; return s; }
    if (!e) { perr_here(P, "unexpected symbol"); s->t = N_CALL; s->e1 = NULL; return s; }
    if (tok_is(P, '=') || tok_is(P, ',')) {
        ex **targets = (ex **)wb_lv_arena_alloc(P->L, 8 * sizeof(ex *));
        int nt = 0;
        targets[nt++] = e;
        while (tok_is(P, ',')) {
            /* PUC runs out of C levels on a 500-name assignment list; the suite only
             * requires the failure to say "too many" or "overflow" (errors.lua:646). */
            if (nt >= 200) { perr_here(P, "too many variables in assignment"); break; }
            wb_lv_next_tok(P);
            ex *t = parse_prefix(P);
            if (P->err) break;
            targets[nt++] = t;
        }
        /* Only a name or an index expression can be assigned to: `0 = 1` is a
         * syntax error, not an assignment to a temporary (literals.lua:125
         * loads one byte at a time and requires the failure). */
        for (int i = 0; i < nt; i++)
            if (targets[i] && targets[i]->t != N_NAME && targets[i]->t != N_INDEX) {
                perr_here(P, "unexpected symbol");
                break;
            }
        if (P->err) return s;
        for (int i = 0; i < nt; i++)
            if (targets[i] && targets[i]->t == N_NAME && const_local(P, targets[i]->name)) {
                char cbuf[160];
                snprintf(cbuf, sizeof cbuf,
                         "attempt to assign to const variable '%s'", targets[i]->name);
                perr_here(P, cbuf);
                break;
            }
        expect(P, '=', "'=' expected");
        int n = 0;
        ex **vals = parse_explist(P, &n);
        s->t = N_ASSIGN; s->list = targets; s->nlist = nt;
        s->keys = vals; s->e4 = (ex *)(intptr_t)n;
        return s;
    }
    /* expression statement: the expression node IS the statement. Lua only
     * allows a call here; anything else is a syntax error. */
    if (e->t != N_CALL && e->t != N_METHOD) {
        perr_here(P, "syntax error");
    }
    return e;
}

/* --------------------------------------------------------------- blocks */

static ex *parse_block_impl(parser *P, int until, int *matched) {
    int nconst0 = P->nconst;
    int nsc0 = P->nsc;                 /* the scoped-name stack ends with the block */
    P->blk++; P->blkid++;
    if (P->nblkstk >= P->cblkstk) {
        int nc = P->cblkstk ? P->cblkstk * 2 : 16;
        int *nv = (int *)realloc(P->blkstk, (size_t)nc * sizeof(int));
        if (nv) { P->blkstk = nv; P->cblkstk = nc; }
    }
    if (P->nblkstk < P->cblkstk) P->blkstk[P->nblkstk++] = P->blkid;
    ex *b = espawn(P->pl);
    if (!b) { perr_here(P, "out of AST pool"); return NULL; }
    b->t = N_BLOCK; b->line = P->cur.line; b->op = 0;   /* op==1 marks a jump target */
    ex **stmts = NULL; int ns = 0, cap = 0;
    *matched = 0;
    for (;;) {
        int tt = P->cur.type;
        int hit = 0;
        if (tt == T_EOF) break;
        if ((until & U_END)    && tt == T_END)    { P->endline = P->cur.line; wb_lv_next_tok(P); *matched = U_END;    hit = 1; }
        if ((until & U_ELSE)   && tt == T_ELSE)   { wb_lv_next_tok(P); *matched = U_ELSE;   hit = 1; }
        if ((until & U_ELSEIF) && tt == T_ELSEIF) { *matched = U_ELSEIF;                    hit = 1; }
        if ((until & U_UNTIL)  && tt == T_UNTIL)  { wb_lv_next_tok(P); *matched = U_UNTIL;  hit = 1; }
        if (hit) break;
        ex *st = parse_stmt(P);
        if (ns >= cap) { cap = cap ? cap * 2 : 8; stmts = (ex **)realloc(stmts, (size_t)cap * sizeof(*stmts)); }
        stmts[ns++] = st;
        if (P->err) break;
    }
    b->list = stmts; b->nlist = ns;
    P->blk--;
    if (P->nblkstk > 0) P->nblkstk--;
    P->nconst = nconst0;          /* leaving a block ends its locals (shadowing) */
    /* ...and so does the NAME-resolution stack. Leaving it populated made a later
     * block's `C` resolve to an earlier block's CLOSED `local C`: measured with
     * coroutine.lua, where `C = function () return C() end` in a dead else branch
     * captured the weak-table block's closed `local C` and the whole chunk then
     * executed the wrong statements (a bare "assertion failed!" around line 139). */
    P->nsc = nsc0;
    return b;
}

static ex *parse_block(parser *P, int *matched) {
    if (P->depth >= WB_LV_MAX_DEPTH) { perr_here(P, "chunk has too many syntax levels"); return NULL; }
    P->depth++;
    ex *b = parse_block_impl(P, U_END | U_ELSE | U_ELSEIF | U_UNTIL, matched);
    P->depth--;
    return b;
}

const char *wb_lv_parse_driver_n(wb_lv *L, const char *src, size_t len, pool *pl, ex **out) {
    parser P;
    memset(&P, 0, sizeof P);
    P.src = src; P.len = len; P.line = 1; P.L = L; P.pl = pl; P.p = 0;
    wb_lv_next_tok(&P);
    /* Slot 0 belongs to the CHUNK. Without reserving it the first function to be
     * parsed got index 0 -- the chunk's own id -- so note_name's "add to every
     * function inside the owner" loop (owner+1 .. fnid) added nothing, and EVERY
     * closure ended up with nup = 0: debug.getupvalue and the cell pinning had
     * nothing to look at. */
    { int nc0 = 8; P.cups = nc0; P.nups = 1;
      P.ups = (struct uplist *)calloc((size_t)nc0, sizeof(*P.ups)); }
    P.declnode = (ex **)calloc(512, sizeof(ex *));
    P.cdeclnode = P.declnode ? 512 : 0;
    int m = 0;
    ex *root = parse_block(&P, &m);
    p_validate_gotos(&P);                    /* root-scope goto validation */
    /* CELLS: mark every declaration some nested function captures. Boxing is then
     * decided where the declaration runs, not guessed at closure creation. */
    if (getenv("WUA_PARSEDBG")) fprintf(stderr, "PARSE ndecl=%d cdeclnode=%d nsc=%d nups=%d\n", P.ndecl, P.cdeclnode, P.nsc, P.nups);
    if (P.declnode) {
        for (int f = 0; f < P.nups; f++)
            for (int u = 0; u < P.ups[f].n; u++) {
                int d = P.ups[f].decl ? P.ups[f].decl[u] : -1;
                if (d < 0 || d >= P.cdeclnode) continue;
                ex *nd = P.declnode[d];
                if (!nd) continue;
                if (nd->t == N_FUNC) {
                    for (int pi = 0; nd->pdecl && pi < nd->nlist; pi++)
                        if (nd->pdecl[pi] == d) nd->pmask |= (int64_t)1 << pi;
                } else {
                    nd->op |= 2;
                    if (getenv("WUA_PARSEDBG"))
                        fprintf(stderr, "CELL decl=%d line=%d name=%s t=%d\n", d, nd->line,
                                nd->names && nd->nlist ? nd->names[0] : "?", (int)nd->t);
                }
            }
        free(P.declnode);
    }
    free(P.label); free(P.ldep); free(P.gotol); free(P.gdep); free(P.gres);
    free(P.cname); free(P.cdep); free(P.cflag);
    free(P.lit); free(P.litlen);
    free(P.lblk); free(P.lline); free(P.gline); free(P.gidx); free(P.gseq); free(P.blkstk);
    free(P.vblk); free(P.allname); free(P.allblk); free(P.bstack);
    if (P.err || L->has_err) {
        if (!L->err[0]) snprintf(L->err, sizeof L->err, "parse error");
        return L->err;
    }
    if (!tok_is(&P, T_EOF)) {
        snprintf(L->err, sizeof L->err, "unexpected symbol (line %d)", P.line);
        return L->err;
    }
    *out = root;
    return NULL;
}

const char *wb_lv_parse_driver(wb_lv *L, const char *src, pool *pl, ex **out) {
    return wb_lv_parse_driver_n(L, src, strlen(src), pl, out);
}

/* The CHUNK's own activelines: parse_funcbody builds them for every nested
 * function, but the chunk's function object is created by the host after parsing,
 * so it had none and debug.getinfo("L") fell back to "every line from linedefined
 * to lastlinedefined" (measured: load("\n\n return 1") reported 1,2,3 where the
 * reference reports only 3 -- db.lua:248-252). */
void wb_lv_root_activelines(wb_lv *L, ex *root, int **v, int *n) {
    int *arr = NULL, cnt = 0, cap = 0;
    parser tmp;                       /* al_walk only needs the arena */
    memset(&tmp, 0, sizeof tmp);
    tmp.L = L;
    if (!root) { *v = NULL; *n = 0; return; }
    al_walk(&tmp, root, &arr, &cnt, &cap);
    if (root->endline > 0) al_add(&tmp, root->endline, &arr, &cnt, &cap);
    *v = arr; *n = cnt;
}
