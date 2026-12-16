/*
 * wb_lv_string.c -- the string library, including a Lua-pattern matcher.
 * See wb_lv_internal.h.
 */
#include "wb_lv_internal.h"
#include "wb_lv_bc.h"

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------- classes */

static int match_class(int c, int cl) {
    int res;
    if (c < 0 || c > 255) return (cl == c);
    switch (tolower((unsigned char)cl)) {   /* Lua: lowercase the class code so
                                             * uppercase %A/%D/%W negate via the
                                             * isupper() flip below */
    case 'a': res = isalpha(c); break;
    case 'c': res = iscntrl(c); break;
    case 'd': res = isdigit(c); break;
    case 'g': res = isgraph(c); break;
    case 'l': res = islower(c); break;
    case 'p': res = ispunct(c); break;
    case 's': res = isspace(c); break;
    case 'u': res = isupper(c); break;
    case 'w': res = isalnum(c); break;
    case 'x': res = isxdigit(c); break;
    case 'z': res = (c == 0); break;      /* %z is the zero byte, %Z everything else */
    default: return (cl == c);
    }
    if (isupper(cl)) res = !res;
    return res;
}

/* -------------------------------------------------------------- matcher */

#define MAXCAPTURES 32
#define CAP_UNFINISHED (-1)
#define CAP_POSITION (-2)
#define L_ESC '%'

typedef struct {
    wb_lv *L;                    /* for errors raised from inside the matcher */
    const char *src_init;
    const char *src_end;
    const char *p_end;
    int level;
    int depth;                   /* recursion depth of match()               */
    struct { const char *init; ptrdiff_t len; } capture[MAXCAPTURES];
} matchstate;

static const char *match(matchstate *ms, const char *s, const char *p);

/* lstrlib's check_capture: an out-of-range or unfinished capture index is an
 * ERROR, not a failed match -- gsub("alo", "(%0)", "") must raise
 * "invalid capture index %0" (pm.lua's checkerror). */
static int check_capture(matchstate *ms, int l) {
    l -= '1';
    if (l < 0 || l >= ms->level || ms->capture[l].len == CAP_UNFINISHED) {
        wb_lv_error(ms->L, "invalid capture index %%%d", l + 1);
        return -1;
    }
    return l;
}

static int capture_to_close(matchstate *ms) {
    int level = ms->level;
    for (level--; level >= 0; level--)
        if (ms->capture[level].len == CAP_UNFINISHED) return level;
    return -1;
}

/* lstrlib's classend, with its errors: a '%' at the end of the pattern, a
 * character class that never closes, and (handled at the '%f' site) a frontier
 * without '['. Returning "p + 1" past the end made the malformed-pattern cases
 * read out of bounds and crash (pm.lua's malform() block). */
static const char *classend(matchstate *ms, const char *p) {
    switch (*p++) {
    case L_ESC: {
        if (p >= ms->p_end) {
            wb_lv_error(ms->L, "malformed pattern (ends with '%%')");
            return ms->p_end;
        }
        return p + 1;
    }
    case '[':
        if (p < ms->p_end && *p == '^') p++;
        do {
            if (p >= ms->p_end) {
                wb_lv_error(ms->L, "malformed pattern (missing ']')");
                return ms->p_end;
            }
            if (*p++ == L_ESC) {
                if (p >= ms->p_end) {
                    wb_lv_error(ms->L, "malformed pattern (missing ']')");
                    return ms->p_end;
                }
                p++;
            }
        } while (p >= ms->p_end || *p != ']');
        return p + 1;
    default: return p;
    }
}

static int matchbracketclass(int c, const char *p, const char *ec) {
    int sig = 1;
    if (*(p + 1) == '^') { sig = 0; p++; }
    while (++p < ec) {
        if (*p == L_ESC) {
            p++;
            if (match_class(c, (unsigned char)*p)) return sig;
        } else if (*(p + 1) == '-' && (p + 2 < ec)) {
            p += 2;
            if ((unsigned char)*(p - 2) <= c && c <= (unsigned char)*p) return sig;
        } else if ((unsigned char)*p == c) return sig;
    }
    return !sig;
}

static int singlematch(matchstate *ms, const char *s, const char *p, const char *ep) {
    if (s >= ms->src_end) return 0;
    int c = (unsigned char)*s;
    switch (*p) {
    case '.': return 1;
    case L_ESC:
        /* a '%' at the very end has nothing to escape */
        if (p + 1 >= ms->p_end || p + 1 >= ep) {
            wb_lv_error(ms->L, "malformed pattern (ends with '%%')");
            return 0;
        }
        return match_class(c, (unsigned char)*(p + 1));
    case '[': return matchbracketclass(c, p, ep - 1);
    default: return ((unsigned char)*p == c);
    }
}

static const char *matchbalance(matchstate *ms, const char *s, const char *p) {
    if (p >= ms->p_end - 1) {
        wb_lv_error(ms->L, "malformed pattern (missing arguments to '%%b')");
        return NULL;
    }
    if (*s != *p) return NULL;
    int b = *p, e = *(p + 1), cont = 1;
    while (++s < ms->src_end) {
        if (*s == e) { if (--cont == 0) return s + 1; }
        else if (*s == b) cont++;
    }
    return NULL;
}

static const char *max_expand(matchstate *ms, const char *s, const char *p, const char *ep) {
    ptrdiff_t i = 0;
    while (singlematch(ms, s + i, p, ep)) i++;
    while (i >= 0) {
        const char *res = match(ms, s + i, ep + 1);
        if (res) return res;
        i--;
    }
    return NULL;
}

static const char *min_expand(matchstate *ms, const char *s, const char *p, const char *ep) {
    for (;;) {
        const char *res = match(ms, s, ep + 1);
        if (res) return res;
        if (singlematch(ms, s, p, ep)) s++;
        else return NULL;
    }
}

static const char *start_capture(matchstate *ms, const char *s, const char *p, int what) {
    const char *res;
    int level = ms->level;
    if (level >= MAXCAPTURES) return NULL;
    ms->capture[level].len = what;
    ms->capture[level].init = s;
    ms->level = level + 1;
    if ((res = match(ms, s, p)) == NULL) ms->level--;
    return res;
}

static const char *end_capture(matchstate *ms, const char *s, const char *p) {
    int l = capture_to_close(ms);
    const char *res;
    if (l < 0) {
        wb_lv_error(ms->L, "invalid pattern capture");
        return NULL;
    }
    ms->capture[l].len = s - ms->capture[l].init;
    if ((res = match(ms, s, p)) == NULL) ms->capture[l].len = CAP_UNFINISHED;
    return res;
}

static const char *match_capture(matchstate *ms, const char *s, int l) {
    size_t len;
    l = check_capture(ms, l);
    if (l < 0) return NULL;
    len = (size_t)ms->capture[l].len;
    if ((size_t)(ms->src_end - s) >= len && memcmp(ms->capture[l].init, s, len) == 0)
        return s + len;
    return NULL;
}

/* PUC's matcher gives up past a depth limit instead of running the C stack out:
 * a pattern whose captures recurse (pm.lua/cstack.lua) must raise "pattern too
 * complex", not hang or return the subject unchanged. */
#define WB_LV_MAX_MATCH_DEPTH 200

static const char *match_inner(matchstate *ms, const char *s, const char *p);

static const char *match(matchstate *ms, const char *s, const char *p) {
    if (++ms->depth > WB_LV_MAX_MATCH_DEPTH) {
        ms->depth--;
        wb_lv_error(ms->L, "pattern too complex");
        return NULL;
    }
    const char *res = match_inner(ms, s, p);
    ms->depth--;
    return res;
}

static const char *match_inner(matchstate *ms, const char *s, const char *p) {
    if (ms->level == 0 && s == NULL) return NULL;
    while (p < ms->p_end) {
        switch (*p) {
        case '(':
            return (*(p + 1) == ')') ? start_capture(ms, s, p + 2, CAP_POSITION)
                                     : start_capture(ms, s, p + 1, CAP_UNFINISHED);
        case ')': return end_capture(ms, s, p + 1);
        case '$':
            if ((p + 1) == ms->p_end) return (s == ms->src_end) ? s : NULL;
            goto dflt;
        case L_ESC:
            switch (*(p + 1)) {
            case 'b': {
                s = matchbalance(ms, s, p + 2);
                if (s == NULL) return NULL;
                p += 4;
                continue;
            }
            case 'f': {
                const char *ep;
                p += 2;
                if (p >= ms->p_end || *p != '[') {
                    wb_lv_error(ms->L, "missing '[' after '%%f' in pattern");
                    return NULL;
                }
                ep = classend(ms, p);
                int previous = (s == ms->src_init) ? '\0' : (unsigned char)*(s - 1);
                int current = (s < ms->src_end) ? (unsigned char)*s : '\0';
                if (!matchbracketclass(previous, p, ep - 1) &&
                     matchbracketclass(current, p, ep - 1)) {
                    p = ep;
                    continue;
                }
                return NULL;
            }
            case '0': case '1': case '2': case '3': case '4':
            case '5': case '6': case '7': case '8': case '9': {
                s = match_capture(ms, s, (unsigned char)*(p + 1));
                if (s == NULL) return NULL;
                p += 2;
                continue;
            }
            default: goto dflt;
            }
            break;
        default: dflt: {
            const char *ep = classend(ms, p);
            if (!singlematch(ms, s, p, ep)) {
                if (*ep == '*' || *ep == '?' || *ep == '-') { p = ep + 1; continue; }
                return NULL;
            }
            switch (*ep) {
            case '?': {
                const char *res = match(ms, s + 1, ep + 1);
                if (res) return res;
                p = ep + 1;
                continue;
            }
            case '+': return max_expand(ms, s + 1, p, ep);
            case '*': return max_expand(ms, s, p, ep);
            case '-': return min_expand(ms, s, p, ep);
            default: s++; p = ep; continue;
            }
        }
        }
    }
    return s;
}

/* push the captures of a finished match */
static int push_captures(wb_lv *L, matchstate *ms, const char *s, const char *e, wb_lv_value *out) {
    int nlevels = (ms->level == 0 && s) ? 1 : ms->level;
    if (nlevels > MAXCAPTURES) nlevels = MAXCAPTURES;
    for (int i = 0; i < nlevels; i++) {
        if (i < ms->level) {
            if (ms->capture[i].len == CAP_POSITION) {
                out[i].t = WB_LV_INT;
                out[i].as.i = (int64_t)(ms->capture[i].init - ms->src_init) + 1;
            } else if (ms->capture[i].len == CAP_UNFINISHED) {
                /* "(" without its ")" never completed: an error, not a length of
                 * -1 handed to the interner as a huge size (this crashed on
                 * pm.lua's malform("(.")). */
                wb_lv_error(L, "unfinished capture");
                return 0;
            } else {
                size_t len = (size_t)ms->capture[i].len;
                out[i] = wb_lv_strl(wb_lv_intern(L, ms->capture[i].init, len), len);
            }
        } else {
            /* no captures: the whole match */
            out[i] = wb_lv_strl(wb_lv_intern(L, s, (size_t)(e - s)), (size_t)(e - s));
        }
    }
    return nlevels;
}

/* --------------------------------------------------------- primitives */

static int posrelat(int64_t pos, size_t len) {
    if (pos >= 0) return (int)pos;
    if ((size_t)(-pos) > len) return 0;
    return (int)(len + (size_t)pos + 1);
}

static wb_lv_value s_len(wb_lv *L, wb_lv_value *a, int n) {
    (void)L;
    if (n < 1 || a[0].t != WB_LV_STR) return wb_lv_nil();
    return wb_lv_integer((int64_t)a[0].slen);
}

static int64_t check_i(wb_lv *L, wb_lv_value v, const char *who, int n) {
    int ok;
    int64_t i = wb_lv_tointeger(v, &ok);
    if (!ok) {
        const char *nm = cfname_lookup(L, L->cur_cf);
        if (!nm) nm = who;
        /* a number that is not integral has no integer representation; anything
         * else is the wrong TYPE, and PUC says so */
        if (v.t == WB_LV_NUM || v.t == WB_LV_INT)
            wb_lv_error(L, "bad argument #%d to '%s' (number has no integer representation)", argnum(L, n), nm);
        wb_lv_error(L, "bad argument #%d to '%s' (number expected, got %s)", argnum(L, n), nm,
                    wb_lv_type_name_of(v));
    }
    return i;
}

/* lstrlib's posrelatI / getendpos: the position is clamped to [0, len] BEFORE it
 * is converted to an offset, so string.sub(s, mininteger, maxinteger) is the
 * whole string. Computing mini + len wrapped and produced "". */
static int64_t posrelat_i(int64_t pos, size_t len) {      /* 1-based start */
    if (pos > 0) return pos;
    if (pos == 0) return 1;
    if (pos < -(int64_t)len) return 1;
    return (int64_t)len + pos + 1;
}

static int64_t getendpos(int64_t pos, size_t len) {       /* 1-based inclusive end */
    if (pos > (int64_t)len) return (int64_t)len;
    if (pos >= 0) return pos;
    if (pos < -(int64_t)len) return 0;
    return (int64_t)len + pos + 1;
}

static wb_lv_value s_sub(wb_lv *L, wb_lv_value *a, int n) {
    if (n < 1 || a[0].t != WB_LV_STR) return wb_lv_nil();
    size_t l = a[0].slen;
    int64_t i = posrelat_i(n >= 2 && a[1].t != WB_LV_NIL ? check_i(L, a[1], "sub", 2) : 1, l);
    int64_t j = getendpos(n >= 3 && a[2].t != WB_LV_NIL ? check_i(L, a[2], "sub", 3) : (int64_t)l, l);
    if (i <= j)
        return wb_lv_strl(wb_lv_intern(L, a[0].as.s + i - 1, (size_t)(j - i + 1)), (size_t)(j - i + 1));
    return wb_lv_strl(wb_lv_intern(L, "", 0), 0);
}

static wb_lv_value s_rep(wb_lv *L, wb_lv_value *a, int n) {
    if (n < 1 || a[0].t != WB_LV_STR) return wb_lv_nil();
    int64_t cnt = (n >= 2) ? check_i(L, a[1], "rep", 2) : 0;
    const char *sep = (n >= 3 && a[2].t == WB_LV_STR) ? a[2].as.s : "";
    size_t sl = a[0].slen, sepl = (n >= 3 && a[2].t == WB_LV_STR) ? a[2].slen : 0;
    if (cnt <= 0) return wb_lv_strl(wb_lv_intern(L, "", 0), 0);
    /* lstrlib: "resulting string too large" when the product overflows or passes
     * MAX_SIZE. Without the check a 2 GB request just failed to malloc and the
     * function quietly returned nil (strings.lua:114). */
    size_t unit = sl + sepl;
    if (unit < sl || (size_t)cnt > (size_t)(0x7fffffff) / (unit ? unit : 1)) {
        wb_lv_error(L, "resulting string too large");
        return wb_lv_nil();
    }
    size_t total = (size_t)cnt * sl + (size_t)(cnt - 1) * sepl;
    if (total > 0x7fffffffu) { wb_lv_error(L, "resulting string too large"); return wb_lv_nil(); }
    char *buf = (char *)malloc(total + 1);
    if (!buf) return wb_lv_nil();
    for (int64_t i = 0; i < cnt; i++) {
        memcpy(buf, a[0].as.s, sl); buf += sl;
        if (i + 1 < cnt) { memcpy(buf, sep, sepl); buf += sepl; }
    }
    *buf = 0;
    wb_lv_value r = wb_lv_strl(wb_lv_intern(L, buf - total, total), total);
    free(buf - total);
    return r;
}

static wb_lv_value s_upper(wb_lv *L, wb_lv_value *a, int n) {
    if (n < 1 || a[0].t != WB_LV_STR) return wb_lv_nil();
    size_t l = a[0].slen;
    char *buf = (char *)malloc(l + 1);
    if (!buf) return wb_lv_nil();
    for (size_t i = 0; i < l; i++) buf[i] = (char)toupper((unsigned char)a[0].as.s[i]);
    buf[l] = 0;
    wb_lv_value r = wb_lv_strl(wb_lv_intern(L, buf, l), l);
    free(buf);
    return r;
}

static wb_lv_value s_lower(wb_lv *L, wb_lv_value *a, int n) {
    if (n < 1 || a[0].t != WB_LV_STR) return wb_lv_nil();
    size_t l = a[0].slen;
    char *buf = (char *)malloc(l + 1);
    if (!buf) return wb_lv_nil();
    for (size_t i = 0; i < l; i++) buf[i] = (char)tolower((unsigned char)a[0].as.s[i]);
    buf[l] = 0;
    wb_lv_value r = wb_lv_strl(wb_lv_intern(L, buf, l), l);
    free(buf);
    return r;
}

static wb_lv_value s_reverse(wb_lv *L, wb_lv_value *a, int n) {
    if (n < 1 || a[0].t != WB_LV_STR) return wb_lv_nil();
    size_t l = a[0].slen;
    char *buf = (char *)malloc(l + 1);
    if (!buf) return wb_lv_nil();
    for (size_t i = 0; i < l; i++) buf[i] = a[0].as.s[l - 1 - i];
    buf[l] = 0;
    wb_lv_value r = wb_lv_strl(wb_lv_intern(L, buf, l), l);
    free(buf);
    return r;
}

static wb_lv_value s_byte(wb_lv *L, wb_lv_value *a, int n) {
    if (n < 1 || a[0].t != WB_LV_STR) return wb_lv_nil();
    size_t l = a[0].slen;
    int64_t pi = (n >= 2 && a[1].t != WB_LV_NIL) ? check_i(L, a[1], "byte", 2) : 1;
    int64_t i = posrelat_i(pi, l);
    /* the END defaults to the raw start position (lstrlib passes 'pi'), which is
     * what makes string.byte("hi", -3) an empty interval rather than byte 1 */
    int64_t j = getendpos((n >= 3 && a[2].t != WB_LV_NIL) ? check_i(L, a[2], "byte", 3) : pi, l);
    /* an empty interval yields NO values, not one nil: string.byte(s, 1, 0) must
     * be usable directly as string.char(...)'s argument list (strings.lua:98). */
    if (i > j) return wb_lv_multi_value(L, NULL, 0);
    int64_t cnt = j - i + 1;
    /* wb_lv_multi_value COPIES, so a stack buffer is enough for the common short
     * range: string.byte(s, 1, 10) was allocating twice per call (0.40 us against
     * the reference's 0.05). */
    wb_lv_value sbuf[64];
    wb_lv_value *out = (cnt <= 64) ? sbuf : WB_LV_ALLOCN(wb_lv_value, (size_t)cnt, L);
    if (!out) return wb_lv_nil();
    for (int64_t k = 0; k < cnt; k++) out[k] = wb_lv_integer((unsigned char)a[0].as.s[i - 1 + k]);
    return wb_lv_multi_value(L, out, (int)cnt);
}

static wb_lv_value s_char(wb_lv *L, wb_lv_value *a, int n) {
    /* Each argument must be an EXACT integer in [0,255]; anything else raises.
     * The old version masked with 0xFF and silently stopped at 255 bytes,
     * so string.char(256) returned "\0" and string.char(-1) returned "\255"
     * (strings.lua:101-103). */
    char *buf = (char *)malloc((size_t)n + 1);
    if (!buf) { wb_lv_error(L, "out of memory"); return wb_lv_nil(); }
    for (int i = 0; i < n; i++) {
        int64_t v = 0;
        int ok = 1;
        if (a[i].t == WB_LV_INT) v = a[i].as.i;
        else if (a[i].t == WB_LV_NUM) {
            double d = a[i].as.n;
            if (d != floor(d) || d < -9.2233720368547758e18 || d >= 9.2233720368547758e18) ok = 0;
            else v = (int64_t)d;
        } else if (a[i].t == WB_LV_STR) { int tmp; v = wb_lv_tointeger(a[i], &tmp); ok = tmp; }
        else ok = 0;
        if (!ok) {
            free(buf);
            wb_lv_error(L, "bad argument #%d to 'char' (number has no integer representation)", i + 1);
            return wb_lv_nil();
        }
        if ((uint64_t)v > 255u) {
            free(buf);
            wb_lv_error(L, "bad argument #%d to 'char' (value out of range)", i + 1);
            return wb_lv_nil();
        }
        buf[i] = (char)(unsigned char)v;
    }
    const char *interned = wb_lv_intern(L, buf, (size_t)n);
    free(buf);
    return wb_lv_strl(interned, (size_t)n);
}

/* --------------------------------------------------------------- format */

static void addquoted(wb_lv *L, char **buf, size_t *len, size_t *cap, const char *s, size_t l) {
    (void)L;
    while (*len + l + 3 > *cap) { *cap = *cap * 2 + 32; *buf = (char *)realloc(*buf, *cap); }
#define AQC(ch) do { if (*len + 2 > *cap) { *cap = *cap * 2 + 32; *buf = (char *)realloc(*buf, *cap); } (*buf)[(*len)++] = (ch); } while (0)
    AQC('"');
    for (size_t i = 0; i < l; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\' || c == '\n') { AQC('\\'); AQC((char)c); }
        else if (c < 32 || c == 127) {
            /* lstrlib: "\%d", or "\%03d" when a digit follows (so the escape
             * cannot run into the next character). A NUL therefore prints as
             * \0 (strings.lua:200). */
            char tmp[8];
            int nd = (i + 1 < l) && (s[i + 1] >= '0' && s[i + 1] <= '9');
            snprintf(tmp, sizeof tmp, nd ? "\\%03d" : "\\%d", (int)c);
            size_t tl = strlen(tmp);
            while (*len + tl > *cap) { *cap = *cap * 2 + 32; *buf = (char *)realloc(*buf, *cap); }
            memcpy(*buf + *len, tmp, tl); *len += tl;
        } else AQC((char)c);
    }
    AQC('"');
#undef AQC
}

static wb_lv_value s_format(wb_lv *L, wb_lv_value *a, int n) {
    if (n < 1 || a[0].t != WB_LV_STR) return wb_lv_nil();
    const char *fmt = a[0].as.s;
    size_t fl = a[0].slen;
    /* PUC 5.4.8 does not support '*' width/precision in string.format (manual
     * §6.4: '*' is not a supported modifier), so reject it up front with the
     * message PUC gives.  "%%*" is an escaped '%' plus a literal '*', not a spec. */
    for (size_t k = 0; k < fl; k++) {
        if (fmt[k] == '%') {
            if (k + 1 < fl && fmt[k + 1] == '*') {
                wb_lv_error(L, "invalid conversion '%%*' to 'format'");
            }
            if (k + 1 < fl && fmt[k + 1] == '%') k++;  /* skip escaped '%' */
        }
    }
    char *buf = NULL; size_t len = 0, cap = 0;
    int arg = 1;
    for (size_t i = 0; i < fl; i++) {
        if (fmt[i] != '%') {
            if (len + 2 > cap) { cap = cap * 2 + 32; buf = (char *)realloc(buf, cap); }
            buf[len++] = fmt[i];
            continue;
        }
        i++;
        if (i < fl && fmt[i] == '%') { if (len + 2 > cap) { cap = cap * 2 + 32; buf = (char *)realloc(buf, cap); } buf[len++] = '%'; continue; }
        /* collect the spec */
        char spec[64]; int sp = 0; spec[sp++] = '%';
        while (i < fl && sp < 60 && strchr("-+ #0", fmt[i])) spec[sp++] = fmt[i++];
        /* width: digits, or '*' meaning "take it from the next argument" */
        while (i < fl && sp < 60 && (isdigit((unsigned char)fmt[i]) || fmt[i] == '*')) {
            if (fmt[i] == '*') {
                i++;
                if (arg >= n) { wb_lv_error(L, "bad argument #%d to 'string.format' (no value)", arg + 1); free(buf); return wb_lv_nil(); }
                int w = (int)wb_lv_tointeger(a[arg++], NULL);
                char wb[24]; snprintf(wb, sizeof wb, "%d", w);
                for (char *q = wb; *q && sp < 60; q++) spec[sp++] = *q;
            } else spec[sp++] = fmt[i++];
        }
        if (i < fl && fmt[i] == '.') {
            spec[sp++] = fmt[i++];
            while (i < fl && sp < 60 && (isdigit((unsigned char)fmt[i]) || fmt[i] == '*')) {
                if (fmt[i] == '*') {
                    i++;
                    if (arg >= n) { wb_lv_error(L, "bad argument #%d to 'string.format' (no value)", arg + 1); free(buf); return wb_lv_nil(); }
                    int w = (int)wb_lv_tointeger(a[arg++], NULL);
                    char wb[24]; snprintf(wb, sizeof wb, "%d", w);
                    for (char *q = wb; *q && sp < 60; q++) spec[sp++] = *q;
                } else spec[sp++] = fmt[i++];
            }
        }
        char conv = (i < fl) ? fmt[i] : 0;
        if (sp < 62) spec[sp++] = conv;   /* the conversion char IS part of the spec */
        spec[sp] = 0;
        /* lstrlib validates the specification instead of handing it to snprintf:
         * a width longer than two digits, a flag the conversion does not accept,
         * a precision on %c/%s/%p, or an unknown conversion is an ERROR. Without
         * this, "%100.3d" formatted happily and "%t" printed garbage. */
        if (sp >= 22) {
            wb_lv_error(L, "invalid format (too long)");
            free(buf);
            return wb_lv_nil();
        }
        {
            const char *okflags = NULL;
            int prec_ok = 0;
            switch (conv) {
            case 'a': case 'A': case 'e': case 'E': case 'f': case 'g': case 'G':
                okflags = "-+#0 "; prec_ok = 1; break;
            case 'o': case 'x': case 'X': okflags = "-#0"; prec_ok = 1; break;
            case 'd': case 'i': okflags = "-+0 "; prec_ok = 1; break;
            case 'u': okflags = "-0"; prec_ok = 1; break;
            case 's': okflags = "-"; prec_ok = 1; break;   /* %s takes a precision */
            case 'c': case 'p': okflags = "-"; prec_ok = 0; break;
            case 'q': okflags = ""; prec_ok = 0; break;
            default: okflags = NULL; break;
            }
            /* %q takes no modifiers at all: "%10q" is an error, not a padded
             * literal (strings.lua:384) */
            if (conv == 'q' && sp > 2) {
                wb_lv_error(L, "specifier '%%q' cannot have modifiers");
                free(buf);
                return wb_lv_nil();
            }
            if (!okflags) {
                wb_lv_error(L, "invalid conversion specification: '%s'", spec);
                free(buf);
                return wb_lv_nil();
            }
            const char *q = spec + 1;
            q += strspn(q, okflags);
            if (*q != '0') {
                if (isdigit((unsigned char)*q)) q++;
                if (isdigit((unsigned char)*q)) q++;
                if (*q == '.') {
                    q++;
                    if (prec_ok) {
                        if (isdigit((unsigned char)*q)) q++;
                        if (isdigit((unsigned char)*q)) q++;
                    }
                }
            }
            if (!isalpha((unsigned char)*q)) {
                if (conv == 'q') wb_lv_error(L, "specifier '%%q' cannot have modifiers");
                else wb_lv_error(L, "invalid conversion specification: '%s'", spec);
                free(buf);
                return wb_lv_nil();
            }
        }
        char tmp[512];
        switch (conv) {
        case 'd': case 'i':
        case 'u': case 'o': case 'x': case 'X': {
            if (arg >= n) { wb_lv_error(L, "bad argument #%d to 'string.format' (no value)", arg + 1); free(buf); return wb_lv_nil(); }
            wb_lv_value av = a[arg++];
            int ok = 0;
            int64_t v = wb_lv_tointeger(av, &ok);
            /* Lua 5.4 requires an EXACTLY representable integer here:
             * string.format("%d", 3.5) raises "number has no integer
             * representation". Wua truncated it to 3, silently. */
            if (av.t == WB_LV_NUM && (!ok || av.as.n != (double)v)) ok = 0;
            if (!ok && av.t != WB_LV_INT) {
                wb_lv_error(L, "bad argument #%d to 'string.format' (number has no integer representation)", arg);
                free(buf);
                return wb_lv_nil();
            }
            /* Lua injects its integer length modifier (LUA_INTEGER_FRMLEN,
             * "ll" on this platform) before the conversion so the width
             * matches a 64-bit lua_Integer, and casts to the matching width.
             * Without it, %u/%x/%o of a negative silently truncate to 32 bits. */
            char mod[72];
            size_t le = (size_t)strlen(spec);      /* ends with conv */
            size_t pre = le - 1;
            memcpy(mod, spec, pre); mod[pre] = 'l'; mod[pre + 1] = 'l';
            mod[pre + 2] = conv; mod[pre + 3] = 0;
            if (conv == 'u' || conv == 'o' || conv == 'x' || conv == 'X')
                snprintf(tmp, sizeof tmp, mod, (unsigned long long)v);
            else
                snprintf(tmp, sizeof tmp, mod, (long long)v);
            break;
        }
        case 'c': {
            if (arg >= n) { wb_lv_error(L, "bad argument #%d to 'string.format' (no value)", arg + 1); free(buf); return wb_lv_nil(); }
            int v = (int)wb_lv_tointeger(a[arg++], NULL);
            snprintf(tmp, sizeof tmp, spec, v);
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            if (arg >= n) { wb_lv_error(L, "bad argument #%d to 'string.format' (no value)", arg + 1); free(buf); return wb_lv_nil(); }
            double v = wb_lv_tonumber(a[arg++], NULL);
            snprintf(tmp, sizeof tmp, spec, v);
            /* Lua prints %a with no precision as the SHORTEST form: 1.0 is
             * "0x1p+0", not C's "0x1.0000000000000p+0" (which is what
             * string.format("%a", 1.0) produced here and why math.lua's float
             * formatting block diverged). Drop trailing mantissa zeros when
             * the caller gave no precision. */
            if ((conv == 'a' || conv == 'A') && !strchr(spec, '.')) {
                char *dot = strchr(tmp, '.');
                char *expo = strpbrk(tmp, (conv == 'a') ? "p" : "P");
                if (dot && expo) {
                    char *t = expo;
                    while (t > dot + 1 && t[-1] == '0') t--;
                    if (t == dot + 1) t = dot;         /* no fraction left */
                    memmove(t, expo, strlen(expo) + 1);
                }
            }
            break;
        }
        case 's': {
            if (arg >= n) { wb_lv_error(L, "bad argument #%d to 'string.format' (no value)", arg + 1); free(buf); return wb_lv_nil(); }
            wb_lv_value sv = a[arg++];
            wb_lv_table *sm = (sv.t == WB_LV_STR) ? L->string_meta : wb_lv_getmetatable(L, sv);
            if (sm) {
                wb_lv_value f = wb_lv_table_get(L, sm, wb_lv_str("__tostring"));
                if (f.t == WB_LV_FUNCTION || f.t == WB_LV_CFUNCTION) sv = wb_lv_call(L, f, &a[arg-1], 1);
            }
            const char *sa; size_t sla;
            if (sv.t == WB_LV_STR) { sa = sv.as.s; sla = sv.slen; }
            else { const char *t = wb_lv_tostring_intern(L, sv); sa = t; sla = strlen(t); }
            /* lstrlib: with no modifiers the whole string goes in; WITH modifiers
             * a NUL is an error, because the C formatter cannot see past it
             * (strings.lua:240 checkerror("contains zeros", format, "%10s", "\0")). */
            if (strlen(spec) > 2 && sla != (size_t)strlen(sa)) {
                wb_lv_error(L, "bad argument #%d to 'string.format' (string contains zeros)", arg);
                free(buf);
                return wb_lv_nil();
            }
            if (strchr(spec, '.') == NULL && sla != (size_t)strlen(sa)) {
                /* embedded NUL: strlen truncates, so emit the bytes + width */
                int width = 0; const char *wq = spec + 1;
                for (; *wq && strchr("-+ #0", *wq); wq++);
                for (; isdigit((unsigned char)*wq); wq++) width = width * 10 + (*wq - '0');
                char pad = strchr(spec, '0') ? '0' : ' ';
                int left = strchr(spec, '-') != NULL;
                size_t outn = sla > (size_t)width ? sla : (size_t)width;
                while (len + outn + 2 > cap) { cap = cap * 2 + 32; buf = (char *)realloc(buf, cap); }
                if (!left) for (int w = width - (int)sla; w > 0; w--) buf[len++] = pad;
                memcpy(buf + len, sa, sla); len += sla;
                if (left) for (int w = width - (int)sla; w > 0; w--) buf[len++] = ' ';
                continue;
            }
            {
                /* Size the temporary from the argument: a 2000-byte string with
                 * "%20s" must come out whole (strings.lua:216), and the old fixed
                 * 512-byte tmp truncated it. */
                int width = 0; const char *wq = spec + 1;
                for (; *wq && strchr("-+ #0", *wq); wq++);
                for (; isdigit((unsigned char)*wq); wq++) width = width * 10 + (*wq - '0');
                size_t need = (sla > (size_t)width ? sla : (size_t)width) + 32;
                char *tb = (char *)malloc(need);
                if (!tb) { free(buf); return wb_lv_nil(); }
                snprintf(tb, need, spec, sa);
                size_t tl2 = strlen(tb);
                while (len + tl2 + 1 > cap) { cap = cap * 2 + 32; buf = (char *)realloc(buf, cap); }
                memcpy(buf + len, tb, tl2); len += tl2;
                free(tb);
                continue;
            }
        }
        case 'q': {
            if (arg >= n) { wb_lv_error(L, "bad argument #%d to 'string.format' (no value)", arg + 1); free(buf); return wb_lv_nil(); }
            {
                wb_lv_value qv = a[arg++];
                char lit[64];
                switch (qv.t) {
                case WB_LV_STR:
                    addquoted(L, &buf, &len, &cap, qv.as.s, qv.slen);
                    continue;
                case WB_LV_INT: {
                    /* lstrlib's addliteral: mininteger cannot be written as a
                     * positive literal, so it goes out as a hex subtraction */
                    if (qv.as.i == INT64_MIN) snprintf(lit, sizeof lit, "0x%llx", (unsigned long long)qv.as.i);
                    else snprintf(lit, sizeof lit, "%lld", (long long)qv.as.i);
                    break;
                }
                case WB_LV_NUM: {
                    double d = qv.as.n;
                    if (d != d) snprintf(lit, sizeof lit, "(0/0)");
                    else if (isinf(d)) snprintf(lit, sizeof lit, d > 0 ? "1e9999" : "-1e9999");
                    else snprintf(lit, sizeof lit, "%a", d);   /* hex: exact round trip */
                    break;
                }
                case WB_LV_NIL: snprintf(lit, sizeof lit, "nil"); break;
                case WB_LV_BOOL: snprintf(lit, sizeof lit, qv.as.b ? "true" : "false"); break;
                default:
                    wb_lv_error(L, "value has no literal form");
                    free(buf);
                    return wb_lv_nil();
                }
                size_t ll = strlen(lit);
                while (len + ll + 1 > cap) { cap = cap * 2 + 32; buf = (char *)realloc(buf, cap); }
                memcpy(buf + len, lit, ll); len += ll;
            }
            continue;
        }
        case 'p': {
            /* %p: collectable values format as their address, everything else
             * (numbers, booleans, nil) as "(null)" (strings.lua:165). */
            if (arg >= n) { wb_lv_error(L, "bad argument #%d to 'string.format' (no value)", arg + 1); free(buf); return wb_lv_nil(); }
            wb_lv_value v = a[arg++];
            const void *pp = NULL;
            switch (v.t) {
            case WB_LV_TABLE:    pp = v.as.tab; break;
            case WB_LV_FUNCTION: pp = v.as.fn; break;
            case WB_LV_CFUNCTION: pp = (const void *)(uintptr_t)v.as.cf->f; break;
            case WB_LV_STR:      pp = v.as.s; break;
            default: pp = NULL; break;
            }
            {
                char body[64];
                if (pp) snprintf(body, sizeof body, "0x%012llx", (unsigned long long)(uintptr_t)pp);
                else snprintf(body, sizeof body, "(null)");
                /* honour flags/width like any other conversion: "%10p" pads,
                 * "%-12p" left-justifies (strings.lua:178) */
                size_t le = strlen(spec);
                char wspec[32];
                if (le >= 2 && le < sizeof wspec) {
                    memcpy(wspec, spec, le - 1); wspec[le - 1] = 's'; wspec[le] = 0;
                    snprintf(tmp, sizeof tmp, wspec, body);
                } else snprintf(tmp, sizeof tmp, "%s", body);
            }
            break;
        }
        default:
            free(buf);
            return wb_lv_nil();
        }
        size_t tl = strlen(tmp);
        while (len + tl + 1 > cap) { cap = cap * 2 + 32; buf = (char *)realloc(buf, cap); }
        memcpy(buf + len, tmp, tl); len += tl;
    }
    if (buf) buf[len] = 0;
    wb_lv_value r = wb_lv_strl(wb_lv_intern(L, buf ? buf : "", len), len);
    free(buf);
    return r;
}

/* ------------------------------------------------------ pattern matching */

static wb_lv_value s_find(wb_lv *L, wb_lv_value *a, int n) {
    if (n < 2 || a[0].t != WB_LV_STR || a[1].t != WB_LV_STR) return wb_lv_nil();
    size_t ls = a[0].slen, lp = a[1].slen;
    int64_t init = (n >= 3) ? wb_lv_tointeger(a[2], NULL) : 1;
    int i = posrelat(init, ls);
    if (i < 1) i = 1;
    if (i > (int)ls + 1) return wb_lv_nil();
    int plain = (n >= 4) && wb_lv_truthy(a[3]);
    if (plain || lp == 0) {
        const char *found = NULL;
        if (lp == 0) found = a[0].as.s + (i - 1);
        else {
            for (int k = i - 1; k + (int)lp <= (int)ls; k++)
                if (memcmp(a[0].as.s + k, a[1].as.s, lp) == 0) { found = a[0].as.s + k; break; }
        }
        if (!found) return wb_lv_nil();
        wb_lv_value out[2];
        out[0] = wb_lv_integer(found - a[0].as.s + 1);
        out[1] = wb_lv_integer(found - a[0].as.s + (int64_t)lp);
        return wb_lv_multi_value(L, out, 2);
    }
    matchstate ms;
    memset(&ms, 0, sizeof ms); ms.L = L; ms.depth = 0;
    ms.src_init = a[0].as.s;
    ms.src_end = a[0].as.s + ls;
    ms.p_end = a[1].as.s + lp;
    int anchor = (a[1].as.s[0] == '^');
    const char *p = a[1].as.s + (anchor ? 1 : 0);
    const char *s = a[0].as.s + (i - 1);
    do {
        ms.level = 0;
        const char *e = match(&ms, s, p);
        if (e) {
            wb_lv_value out[MAXCAPTURES + 2];
            out[0] = wb_lv_integer(s - a[0].as.s + 1);
            out[1] = wb_lv_integer(e - a[0].as.s);
            int nc = push_captures(L, &ms, NULL, NULL, out + 2);
            return wb_lv_multi_value(L, out, nc + 2);
        }
        s++;
    } while (s <= ms.src_end && !anchor);
    return wb_lv_nil();
}

static wb_lv_value s_match(wb_lv *L, wb_lv_value *a, int n) {
    if (n < 2 || a[0].t != WB_LV_STR || a[1].t != WB_LV_STR) return wb_lv_nil();
    size_t ls = a[0].slen, lp = a[1].slen;
    int64_t init = (n >= 3) ? wb_lv_tointeger(a[2], NULL) : 1;
    int i = posrelat(init, ls);
    if (i < 1) i = 1;
    if (i > (int)ls + 1) return wb_lv_nil();
    matchstate ms;
    memset(&ms, 0, sizeof ms); ms.L = L; ms.depth = 0;
    ms.src_init = a[0].as.s;
    ms.src_end = a[0].as.s + ls;
    ms.p_end = a[1].as.s + lp;
    int anchor = (a[1].as.s[0] == '^');
    const char *p = a[1].as.s + (anchor ? 1 : 0);
    const char *s = a[0].as.s + (i - 1);
    do {
        ms.level = 0;
        const char *e = match(&ms, s, p);
        if (e) {
            wb_lv_value out[MAXCAPTURES];
            int nc = push_captures(L, &ms, s, e, out);
            return wb_lv_multi_value(L, out, nc);
        }
        s++;
    } while (s <= ms.src_end && !anchor);
    return wb_lv_nil();
}

typedef struct { const char *src; size_t ls; const char *pat; size_t lp; size_t pos; const char *lastmatch; int started; int done; } gmatch_state;

static wb_lv_value iter_gmatch(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)n;
    gmatch_state *st = (gmatch_state *)ud;
    matchstate ms;
    /* lstrlib's gmatch_aux: the scan restarts at the END of the previous match,
     * and a match that ends where the previous one ended is REJECTED (the scan
     * then advances a byte). Advancing past empty matches instead of rejecting
     * them produced two matches per boundary ("-a--b--c--" instead of
     * "-a-b-c-", pm.lua:193). */
    if (st->done) return wb_lv_nil();
    const char *s = st->src + st->pos;
    while (s <= st->src + st->ls) {
        memset(&ms, 0, sizeof ms); ms.L = L; ms.depth = 0;
        ms.src_init = st->src;
        ms.src_end = st->src + st->ls;
        ms.p_end = st->pat + st->lp;
        ms.level = 0;
        const char *e = match(&ms, s, st->pat);
        if (e && !(st->started && e == st->lastmatch)) {
            st->lastmatch = e;
            st->started = 1;
            st->pos = (size_t)(e - st->src);
            wb_lv_value out[MAXCAPTURES];
            int nc = push_captures(L, &ms, s, e, out);
            return wb_lv_multi_value(L, out, nc);
        }
        s++;
    }
    return wb_lv_nil();
}

static wb_lv_value s_gmatch(wb_lv *L, wb_lv_value *a, int n) {
    if (n < 2 || a[0].t != WB_LV_STR || a[1].t != WB_LV_STR) return wb_lv_nil();
    gmatch_state *st = (gmatch_state *)calloc(1, sizeof *st);
    st->src = a[0].as.s; st->ls = a[0].slen;
    st->pat = a[1].as.s; st->lp = a[1].slen;
    /* Lua 5.4: gmatch(s, p [, init]) starts at the given byte (pm.lua:321) */
    if (n >= 3 && a[2].t != WB_LV_NIL) {
        int64_t init = check_i(L, a[2], "gmatch", 3);
        int64_t pos = posrelat_i(init, st->ls);
        if (pos < 1) pos = 1;
        if ((size_t)(pos - 1) > st->ls) st->done = 1;   /* start after the end: no matches */
        else st->pos = (size_t)(pos - 1);
    }
    wb_lv_value it; it.t = WB_LV_CFUNCTION; it.as.cf = wb_lv_cf_make(L, iter_gmatch, st);
    return it;
}

/* Append one gsub replacement to the accumulator. Lua 5.4 semantics: a nil or
 * false result keeps the ORIGINAL match; a string or number is used as the
 * replacement; anything else is an error. Returns 0 on success, -1 once
 * L->has_err is set. */
static int gsub_add_value(wb_lv *L, const char *s, const char *e,
                          wb_lv_value rep, char **buf, size_t *len, size_t *cap) {
    if (rep.t == WB_LV_NIL || (rep.t == WB_LV_BOOL && !rep.as.b)) {
        size_t l = (size_t)(e - s);              /* keep the original match */
        while (*len + l + 1 > *cap) { *cap = *cap * 2 + 32; *buf = (char *)realloc(*buf, *cap); }
        memcpy(*buf + *len, s, l); *len += l;
        return 0;
    }
    if (rep.t == WB_LV_STR) {
        size_t l = rep.slen;
        while (*len + l + 1 > *cap) { *cap = *cap * 2 + 32; *buf = (char *)realloc(*buf, *cap); }
        memcpy(*buf + *len, rep.as.s, l); *len += l;
        return 0;
    }
    if (rep.t == WB_LV_NUM || rep.t == WB_LV_INT) {
        const char *rs = wb_lv_tostring_intern(L, rep);
        size_t l = strlen(rs);
        while (*len + l + 1 > *cap) { *cap = *cap * 2 + 32; *buf = (char *)realloc(*buf, *cap); }
        memcpy(*buf + *len, rs, l); *len += l;
        return 0;
    }
    wb_lv_error(L, "invalid replacement value (a %s)", wb_lv_type_name(rep.t));
    return -1;
}

static wb_lv_value s_gsub(wb_lv *L, wb_lv_value *a, int n) {
    if (n < 3 || a[0].t != WB_LV_STR || a[1].t != WB_LV_STR) {
        /* a missing replacement is an error, not a nil return (pm.lua:269) */
        if (n < 3) wb_lv_error(L, "bad argument #3 to 'gsub' (string/function/table expected)");
        return wb_lv_nil();
    }
    const char *src = a[0].as.s;
    size_t ls = a[0].slen;
    const char *pat = a[1].as.s;
    size_t lp = a[1].slen;
    int64_t maxn = (n >= 4) ? wb_lv_tointeger(a[3], NULL) : (int64_t)ls + 1;
    int anchor = (pat[0] == '^');
    const char *p = pat + (anchor ? 1 : 0);
    char *buf = NULL; size_t len = 0, cap = 0;
    const char *s = src;
    int64_t count = 0;
    int changed = 0;            /* did any replacement actually go in? */
    const char *lastmatch = NULL;   /* end of last accepted match (Lua uses the
                                     * same for skipping empty re-matches) */
    matchstate ms;
    do {
        ms.level = 0; ms.L = L; ms.depth = 0;
        ms.src_init = src; ms.src_end = src + ls; ms.p_end = pat + lp;
        const char *e = match(&ms, s, p);
        if (L->has_err) goto gsub_done;   /* the matcher raised (invalid capture) */
        /* e != lastmatch: an empty match whose end equals the previous match's
         * end is the empty re-match right after a replacement -- Lua ignores
         * it and copies one character instead (a?/a* on 'abc' -> '#b#c#', not
         * '##b#c#') */
        if (e && e != lastmatch) {
            /* lstrlib counts every MATCH in n, but 'changed' is only set when a
             * replacement actually lands; a nil table value or false function
             * result keeps the original text and does not set it. */
            count++;
            if (a[2].t == WB_LV_STR) changed = 1;
            lastmatch = e;
            /* apply the replacement */
            if (a[2].t == WB_LV_STR) {
                /* Walk the replacement by LENGTH: a replacement string may hold
                 * NULs (utf8.charpattern does) and stopping at the first NUL
                 * truncated every '%' -> charpattern substitution (pm.lua's
                 * PU helper, pm.lua:157). */
                const char *rs = a[2].as.s, *re = a[2].as.s + a[2].slen;
                for (const char *r = rs; r < re; r++) {
                    if (*r == '%' && r + 1 >= re) {
                        wb_lv_error(L, "invalid use of '%%' in replacement string");
                        goto gsub_done;
                    }
                    if (*r == '%' && r + 1 < re) {
                        r++;
                        if (*r == '%') { if (len + 2 > cap) { cap = cap*2+32; buf = (char*)realloc(buf, cap); } buf[len++] = '%'; }
                        else if (!isdigit((unsigned char)*r)) {
                            /* lstrlib's add_s: only %% and %1-%9 are meaningful in
                             * a replacement; anything else is an error
                             * (pm.lua:257 checkerror("invalid use of '%%'")). */
                            wb_lv_error(L, "invalid use of '%%' in replacement string");
                            goto gsub_done;
                        }
                        else if (isdigit((unsigned char)*r)) {
                            int ci = *r - '0';
                            if (ci == 0) {                       /* %0 = whole */
                                size_t l = (size_t)(e - s);
                                while (len + l + 1 > cap) { cap = cap*2+32; buf = (char*)realloc(buf, cap); }
                                memcpy(buf + len, s, l); len += l;
                            } else {
                                /* Lua 5.4 get_onecapture: capture ci-1 if it
                                 * exists; else %1 with NO captures is the WHOLE
                                 * match, and any other out-of-range %n errors. */
                                int li = ci - 1;
                                if (li < ms.level) {
                                    ptrdiff_t cl = ms.capture[li].len;
                                    const char *init = ms.capture[li].init;
                                    if (cl == CAP_UNFINISHED) {
                                        wb_lv_error(L, "unfinished capture"); goto gsub_done;
                                    } else if (cl == CAP_POSITION) {
                                        char pb[24];
                                        int pl = snprintf(pb, sizeof pb, "%d",
                                            (int)(init - ms.src_init) + 1);
                                        while (len + (size_t)pl + 1 > cap) { cap = cap*2+32; buf = (char*)realloc(buf, cap); }
                                        memcpy(buf + len, pb, (size_t)pl); len += (size_t)pl;
                                    } else {
                                        while (len + (size_t)cl + 1 > cap) { cap = cap*2+32; buf = (char*)realloc(buf, cap); }
                                        memcpy(buf + len, init, (size_t)cl); len += (size_t)cl;
                                    }
                                } else if (li == 0) {
                                    size_t l = (size_t)(e - s);       /* %1, no captures */
                                    while (len + l + 1 > cap) { cap = cap*2+32; buf = (char*)realloc(buf, cap); }
                                    memcpy(buf + len, s, l); len += l;
                                } else {
                                    wb_lv_error(L, "invalid capture index %%%d", ci);
                                    goto gsub_done;
                                }
                            }
                        }
                    } else {
                        if (len + 2 > cap) { cap = cap*2+32; buf = (char*)realloc(buf, cap); }
                        buf[len++] = *r;
                    }
                }
            } else if (a[2].t == WB_LV_TABLE) {
                wb_lv_value caps[MAXCAPTURES];
                int nc = push_captures(L, &ms, s, e, caps);
                if (nc == 0) {
                    /* no captures: the key is the whole match, not nil */
                    caps[0] = wb_lv_strl(wb_lv_intern(L, s, (size_t)(e - s)), (size_t)(e - s));
                    nc = 1;
                }
                /* a replacement TABLE is indexed with normal semantics, so
                 * __index runs (pm.lua:290 replaces through a metatable) */
                wb_lv_value rep = wb_lv_index(L, a[2], caps[0]);
                if (L->has_err) goto gsub_done;
                if (!(rep.t == WB_LV_NIL || (rep.t == WB_LV_BOOL && !rep.as.b))) changed = 1;
                if (gsub_add_value(L, s, e, rep, &buf, &len, &cap) != 0) goto gsub_done;
            } else if (a[2].t == WB_LV_FUNCTION || a[2].t == WB_LV_CFUNCTION) {
                wb_lv_value caps[MAXCAPTURES];
                int nc = push_captures(L, &ms, s, e, caps);
                if (nc == 0) { caps[0] = wb_lv_strl(wb_lv_intern(L, s, (size_t)(e - s)), (size_t)(e - s)); nc = 1; }
                wb_lv_value rep = wb_lv_call(L, a[2], caps, nc);
                if (L->has_err) goto gsub_done;
                if (!(rep.t == WB_LV_NIL || (rep.t == WB_LV_BOOL && !rep.as.b))) changed = 1;
                if (gsub_add_value(L, s, e, rep, &buf, &len, &cap) != 0) goto gsub_done;
            }
            if (e == s) {
                /* empty match: copy one character and move past it, or the
                 * loop would never advance */
                if (s < src + ls) {
                    if (len + 2 > cap) { cap = cap*2+32; buf = (char*)realloc(buf, cap); }
                    buf[len++] = *s;
                }
                s++;
            } else {
                s = e;
            }
        } else {
            if (s < src + ls) {
                if (len + 2 > cap) { cap = cap*2+32; buf = (char*)realloc(buf, cap); }
                buf[len++] = *s;
            }
            s++;
        }
gsub_done:
        if (count >= maxn) break;
    } while (s <= src + ls && !anchor && !L->has_err);
    if (L->has_err) { free(buf); return wb_lv_nil(); }   /* invalid capture etc. */
    /* nothing changed: Lua returns the SUBJECT itself (identity preserved, which
     * pm.lua:413 checks with %p) together with the match count. */
    if (!changed) {
        free(buf);
        wb_lv_value o[2]; o[0] = a[0]; o[1] = wb_lv_integer(count);
        return wb_lv_multi_value(L, o, 2);
    }
    if (s <= src + ls) {
        size_t rem = (size_t)(src + ls - s);
        while (len + rem + 1 > cap) { cap = cap*2+32; buf = (char*)realloc(buf, cap); }
        memcpy(buf + len, s, rem); len += rem;
    }
    if (buf) buf[len] = 0;
    wb_lv_value out[2];
    out[0] = wb_lv_strl(wb_lv_intern(L, buf ? buf : "", len), len);
    out[1] = wb_lv_integer(count);
    free(buf);
    return wb_lv_multi_value(L, out, 2);
}


/* ----------------------------------------------------------- pack/unpack */

typedef struct {
    size_t off;            /* current offset in the packed bytes (0-based)   */
    int little;            /* endianness: 1 little, 0 big                    */
    int maxalign;          /* 1..16, 0 = unconstrained (& native align)      */
    int err;
} pstate;

static int p_option_size(char c, const char **digits, char **endptr_out);

/* reader primitives -- read/write an integer/floating value at off */
static void putint(unsigned char *out, uint64_t v, size_t n, int little) {
    /* An integer field may be up to 16 bytes wide; only the low 8 carry the value
     * and the rest are zero. Shifting by 8*i for i >= 8 is undefined and wrote a
     * stray byte at index 8 (pack("<I9", 0xAA), tpack.lua:67). */
    memset(out, 0, n);
    size_t k = n < 8 ? n : 8;
    for (size_t i = 0; i < k; i++)
        out[little ? i : n - 1 - i] = (unsigned char)((v >> (8 * i)) & 0xFF);
    if (n > 8) {
        /* sign-extend a negative value into the extra bytes: pack("i16", -1) is
         * sixteen 0xFF bytes (tpack.lua:61) */
        unsigned char fill = ((v >> 63) & 1u) ? 0xFFu : 0x00u;
        for (size_t i = 8; i < n; i++) out[little ? i : n - 1 - i] = fill;
    }
}
static uint64_t getint(const unsigned char *p, size_t n, int little) {
    uint64_t v = 0;
    /* only the low 8 bytes carry the value; shifting by 8*i >= 64 is undefined
     * and produced garbage for wide fields (tpack.lua:84) */
    size_t k = n < 8 ? n : 8;
    for (size_t i = 0; i < k; i++) {
        unsigned char b = p[little ? i : n - 1 - i];
        v |= ((uint64_t)b) << (8 * i);
    }
    return v;
}
static int64_t sgnextend(uint64_t v, size_t n) {
    if (n < 8 && (v >> (8 * n - 1))) v |= (~0ULL) << (8 * n);   /* sign extend */
    return (int64_t)v;
}
static size_t align_next(size_t off, size_t a) {
    if (a <= 1) return off;
    return (off + a - 1) / a * a;
}

/* parse an option char at *fp (already skipped over the option); consumes any
 * trailing digit string and returns the option's value length (0 = variable). */
static size_t read_size_arg(wb_lv *L, const char **fp, const char *fe) {
    size_t n = 0;
    while (*fp < fe && **fp >= '0' && **fp <= '9') {
        size_t d = (size_t)(**fp - '0');
        /* getnum's overflow check: "c1" followed by 40 zeros is an invalid
         * format, not a wrapped size (tpack.lua:136) */
        if (n > (SIZE_MAX - d) / 10) {
            wb_lv_error(L, "invalid format");
            return 0;
        }
        n = n * 10 + d;
        (*fp)++;
    }
    return n;
}

/* lstrlib: an explicit integral size must be in [1,16]; "i0", "i17" and "s100"
 * are errors, not silently clamped ("integral size (%d) out of limits [1,16]"). */
/* lstrlib: the effective alignment of a field (min(size, maxalign)) must be a
 * power of two when it is greater than one -- pack("!4i3", 0) is an error, while
 * plain "i3" (alignment 1) is fine. */
static int p_align_ok(wb_lv *L, size_t sz, int maxalign) {
    size_t al = maxalign ? (sz < (size_t)maxalign ? sz : (size_t)maxalign) : 1;
    if (al > 1 && (al & (al - 1))) {
        wb_lv_error(L, "format asks for alignment not power of 2");
        return 0;
    }
    return 1;
}

static int p_size_ok(wb_lv *L, size_t n) {
    if (n < 1 || n > 16) {
        wb_lv_error(L, "integral size (%d) out of limits [1,16]", (int)n);
        return 0;
    }
    return 1;
}

static size_t p_intsize(char c, size_t nice) {
    switch (c) {
    case 'b': case 'B': return 1;
    case 'h': case 'H': return 2;
    case 'l': case 'L': return 4;
    case 'j': case 'J': case 'T': return sizeof(int64_t);
    case 'i': case 'I': return nice ? nice : 4;
    }
    return 0;
}

/* 'X': pad to the alignment of the FOLLOWING option, which is consumed for that
 * alignment only and never packed (ltablib's Kpaddalign). An option with no
 * fixed size ('c', 's', 'z') or the end of the format is an error. */
static size_t p_align_for_x(wb_lv *L, const char **fp, const char *fe, int maxalign) {
    const char *f = *fp;
    /* No whitespace skipping: 'X' looks at the IMMEDIATELY next character, so
     * "X i" is invalid while "XI" is fine (tpack.lua:258 vs 288). */
    if (f >= fe) return 0;
    char c = *f++;
    size_t n = 0;
    while (f < fe && *f >= '0' && *f <= '9') { n = n * 10 + (size_t)(*f - '0'); f++; }
    size_t sz;
    switch (c) {
    case 'b': case 'B': sz = 1; break;
    case 'h': case 'H': sz = 2; break;
    case 'l': case 'L': sz = 4; break;
    case 'j': case 'J': case 'T': sz = sizeof(int64_t); break;
    case 'i': case 'I': sz = n ? n : sizeof(int); break;   /* getnumlimit's default */
    case 'f': sz = 4; break;
    case 'd': case 'n': sz = 8; break;
    case 'x': sz = 1; break;
    default: return 0;
    }
    if ((int)c == 'i' || (int)c == 'I') {
        if (!p_size_ok(L, sz)) return 0;
    }
    *fp = f;
    /* WITHOUT a '!' the default alignment is 1, so 'X' pads nothing:
     * packsize(" b b Xd b Xb x") is 4, not 12 (tpack.lua:269) */
    if (!maxalign) sz = 1;
    else if (sz > (size_t)maxalign) sz = (size_t)maxalign;
    return sz ? sz : 1;
}

static unsigned char *p_grow(const unsigned char *b, size_t *cap, size_t need) {
    while (*cap < need) *cap = *cap ? *cap * 2 : 64;
    return (unsigned char *)realloc((void *)b, *cap);
}

/* padding produced by alignment must be ZERO: realloc leaves it uninitialised and
 * the packed bytes then contain garbage (tpack.lua:254 compares them) */
static unsigned char *p_align_zero(unsigned char *buf, size_t *cap, size_t from, size_t to) {
    if (to <= from) return buf;
    buf = p_grow(buf, cap, to);
    memset(buf + from, 0, to - from);
    return buf;
}

static wb_lv_value s_pack(wb_lv *L, wb_lv_value *a, int n) {
    if (n < 1 || a[0].t != WB_LV_STR) { wb_lv_error(L, "bad argument #1 to 'pack'"); return wb_lv_nil(); }
    const char *f = a[0].as.s; const char *fe = f + a[0].slen;
    pstate st; st.off = 0; st.little = 1; st.maxalign = 0; st.err = 0;
    size_t cap = 0; unsigned char *buf = NULL;
    int arg = 1;
    while (f < fe) {
        char c = *f++;
        if (c == ' ' || c == '\t' || c == '\n') continue;
        size_t optarg = 0;
        if (c == '<') { st.little = 1; continue; }
        if (c == '>') { st.little = 0; continue; }
        if (c == '=') { st.little = 1; continue; }
        if (c == 'X') {
            size_t al = p_align_for_x(L, &f, fe, st.maxalign);
            if (!al) {
                if (!L->has_err) wb_lv_error(L, "invalid next option for option 'X'");
                free(buf);
                return wb_lv_nil();
            }
            size_t nw = align_next(st.off, al);
            buf = p_align_zero(buf, &cap, st.off, nw);
            st.off = nw;
            continue;
        }
        if (c == '!') { const char *b0 = f; st.maxalign = (int)read_size_arg(L, &f, fe); if (f == b0) st.maxalign = 1; if (st.maxalign < 1 || st.maxalign > 16 || (st.maxalign & (st.maxalign - 1))) { free(buf); wb_lv_error(L, "integral size (%d) out of limits [1,16]", st.maxalign); return wb_lv_nil(); } continue; }
        if (c == 'x') { buf = p_align_zero(buf, &cap, st.off, st.off + 1); st.off++; continue; }
        if (c == 'b' || c == 'B' || c == 'h' || c == 'H' || c == 'l' || c == 'L' ||
            c == 'j' || c == 'J' || c == 'T' || c == 'i' || c == 'I') {
            const char *n0 = f;
            size_t argn = read_size_arg(L, &f, fe);
            if (f > n0 && !p_size_ok(L, argn)) { free(buf); return wb_lv_nil(); }
            size_t sz = p_intsize(c, argn);
            if (!p_align_ok(L, sz, st.maxalign)) { free(buf); return wb_lv_nil(); }
            { size_t nw = align_next(st.off, st.maxalign ? (sz < (size_t)st.maxalign ? sz : (size_t)st.maxalign) : 1);
              buf = p_align_zero(buf, &cap, st.off, nw); st.off = nw; }
            if (arg >= n) { free(buf); wb_lv_error(L, "bad argument #%d to 'string.pack' (number expected, got nil)", arg + 1); return wb_lv_nil(); }
            wb_lv_value v = a[arg++];
            int64_t sv = wb_lv_tointeger(v, NULL);
            uint64_t u;
            if (c == 'B' || c == 'H' || c == 'L' || c == 'J' || c == 'I' || c == 'T') {
                /* unsigned: value must be non-negative and fit the field */
                if (sv < 0 || (sz < 8 && (uint64_t)sv > (((uint64_t)1) << (8 * sz)) - 1))
                    { free(buf); wb_lv_error(L, "integer overflow in 'pack'"); return wb_lv_nil(); }
                u = (uint64_t)sv;
            } else {
                /* signed: value must fit the signed range for that size */
                int64_t hi = (sz < 8) ? (((int64_t)1) << (8 * sz - 1)) - 1 : INT64_MAX;
                int64_t lo = (sz < 8) ? -(((int64_t)1) << (8 * sz - 1)) : INT64_MIN;
                if (sv < lo || sv > hi)
                    { free(buf); wb_lv_error(L, "integer overflow in 'pack'"); return wb_lv_nil(); }
                u = (uint64_t)sv;
            }
            buf = p_grow(buf, &cap, st.off + sz); memset(buf + st.off, 0, sz);
            putint(buf + st.off, u, sz, st.little);
            st.off += sz;
            continue;
        }
        if (c == 'f' || c == 'd' || c == 'n') {
            size_t sz = (c == 'f') ? 4 : 8;
            { size_t nw = align_next(st.off, st.maxalign ? (sz < (size_t)st.maxalign ? sz : (size_t)st.maxalign) : 1);
              buf = p_align_zero(buf, &cap, st.off, nw); st.off = nw; }
            if (arg >= n) { free(buf); wb_lv_error(L, "bad argument #%d to 'string.pack' (number expected, got nil)", arg + 1); return wb_lv_nil(); }
            double dv = wb_lv_tonumber(a[arg++], NULL);
            buf = p_grow(buf, &cap, st.off + sz); memset(buf + st.off, 0, sz);
            if (sz == 4) { float fv = (float)dv; memcpy(buf + st.off, &fv, 4);
                if (!st.little) { unsigned char *q = buf + st.off; for (int k = 0; k < 2; k++) { unsigned char t = q[k]; q[k] = q[3 - k]; q[3 - k] = t; } } }
            else { double qv = dv; memcpy(buf + st.off, &qv, 8);
                if (!st.little) { unsigned char *q = buf + st.off; for (int k = 0; k < 4; k++) { unsigned char t = q[k]; q[k] = q[7 - k]; q[7 - k] = t; } } }
            st.off += sz;
            continue;
        }
        if (c == 'z') {
            if (arg >= n) { free(buf); wb_lv_error(L, "bad argument #%d to 'string.pack' (string expected, got nil)", arg + 1); return wb_lv_nil(); }
            wb_lv_value v = a[arg++];
            const char *ss = (v.t == WB_LV_STR) ? v.as.s : wb_lv_tostring_intern(L, v);
            size_t sl = (v.t == WB_LV_STR) ? v.slen : strlen(ss);
            /* a zero-terminated field cannot carry a zero (tpack.lua:205) */
            if ((v.t == WB_LV_STR ? v.slen : strlen(ss)) != strlen(ss)) {
                free(buf);
                wb_lv_error(L, "bad argument #%d to 'pack' (string contains zeros)", arg);
                return wb_lv_nil();
            }
            buf = p_grow(buf, &cap, st.off + sl + 1);
            memcpy(buf + st.off, ss, sl); buf[st.off + sl] = 0;
            st.off += sl + 1;
            continue;
        }
        if (c == 'c') {
            const char *cn0 = f;
            size_t sz = read_size_arg(L, &f, fe);
            if (f == cn0) { free(buf); wb_lv_error(L, "missing size for format option 'c'"); return wb_lv_nil(); }
            if (arg >= n) { free(buf); wb_lv_error(L, "bad argument #%d to 'string.pack' (string expected, got nil)", arg + 1); return wb_lv_nil(); }
            wb_lv_value v = a[arg++];
            const char *ss = (v.t == WB_LV_STR) ? v.as.s : wb_lv_tostring_intern(L, v);
            size_t sl = (v.t == WB_LV_STR) ? v.slen : strlen(ss);
            buf = p_grow(buf, &cap, st.off + sz);
            if (st.off + sz > cap) { /* grown above */ }
            unsigned char *dst = buf + st.off;
            /* a fixed-size field may be padded with zeros but never truncated
             * ("string longer than given size", tpack.lua:236) */
            if (sl > sz) {
                free(buf);
                wb_lv_error(L, "bad argument #%d to 'pack' (string longer than given size)", arg);
                return wb_lv_nil();
            }
            size_t take = sl < sz ? sl : sz;
            memset(dst, 0, sz); if (take) memcpy(dst, ss, take);
            st.off += sz;
            continue;
        }
        if (c == 's') {
            size_t sz = read_size_arg(L, &f, fe);   /* sz = length-prefix bytes */
            if (sz && !p_size_ok(L, sz)) { free(buf); return wb_lv_nil(); }
            if (arg >= n) { free(buf); wb_lv_error(L, "bad argument #%d to 'string.pack' (string expected, got nil)", arg + 1); return wb_lv_nil(); }
            wb_lv_value v = a[arg++];
            const char *ss = (v.t == WB_LV_STR) ? v.as.s : wb_lv_tostring_intern(L, v);
            size_t sl = (v.t == WB_LV_STR) ? v.slen : strlen(ss);
            /* A prefix may be up to 16 bytes wide (tpack.lua:209 packs "s16"). */
            size_t pfb = (sz == 0) ? sizeof(size_t) : sz;
            /* the length must fit in pfb bytes ("string length does not fit in
             * given size", tpack.lua:203) */
            if (pfb < sizeof(size_t) && sl >= ((size_t)1 << (8 * pfb))) {
                free(buf);
                wb_lv_error(L, "bad argument #%d to 'pack' (string length does not fit in given size)", arg);
                return wb_lv_nil();
            }
            buf = p_grow(buf, &cap, st.off + pfb + sl);
            putint(buf + st.off, (uint64_t)sl, pfb, st.little);
            memcpy(buf + st.off + pfb, ss, sl);
            st.off += pfb + sl;
            continue;
        }
        free(buf); wb_lv_error(L, "invalid format option '%c' to 'pack'", c); return wb_lv_nil();
    }
    /* Extra arguments beyond the format are ignored by PUC (it reads one value
     * per option and stops); insufficient values are caught per-spec above. */
    /* out-of-bounds guard should have grown buf by now; build the result */
    if (!buf) buf = (unsigned char *)malloc(1);
    wb_lv_value r = wb_lv_strl(wb_lv_intern(L, (const char *)buf, st.off), st.off);
    free(buf);
    return r;
}

static wb_lv_value s_unpack(wb_lv *L, wb_lv_value *a, int n) {
    if (n < 2 || a[0].t != WB_LV_STR || a[1].t != WB_LV_STR) { wb_lv_error(L, "bad arguments to 'unpack'"); return wb_lv_nil(); }
    const char *f = a[0].as.s; const char *fe = f + a[0].slen;   /* fmt first */
    const unsigned char *src = (const unsigned char *)a[1].as.s;  /* data second */
    size_t slen = a[1].slen;
    pstate st;
    {   /* pos follows string.sub's relative indexing: -1 is the last byte, and
         * a position past the end is "initial position out of string" */
        int64_t pos = (n >= 3) ? (int64_t)wb_lv_tointeger(a[2], NULL) : 1;
        if (pos < 0) pos = (int64_t)slen + pos + 1;
        else if (pos == 0) pos = 1;
        if (pos < 1 || (size_t)pos > slen + 1) {
            wb_lv_error(L, "initial position out of string");
            return wb_lv_nil();
        }
        st.off = (size_t)pos - 1;
    }
    st.little = 1; st.maxalign = 0; st.err = 0;
    wb_lv_value out[256]; int no = 0;
    int failed = 0;
    while (f < fe && !failed) {
        char c = *f++;
        if (c == '<') { st.little = 1; continue; }
        if (c == '>') { st.little = 0; continue; }
        if (c == '=') { st.little = 1; continue; }
        if (c == ' ') { continue; }
        if (c == '!') { const char *b0 = f; st.maxalign = (int)read_size_arg(L, &f, fe); if (f == b0) st.maxalign = 1; if (st.maxalign < 1 || st.maxalign > 16) { failed = 1; break; } continue; }
        if (c == 'X') {
            size_t al = p_align_for_x(L, &f, fe, st.maxalign);
            if (!al) {
                if (!L->has_err) wb_lv_error(L, "invalid next option for option 'X'");
                return wb_lv_nil();
            }
            st.off = align_next(st.off, al);
            continue;
        }
        if (c == 'x') { st.off++; continue; }
        if (c == 'b' || c == 'B' || c == 'h' || c == 'H' || c == 'l' || c == 'L' ||
            c == 'j' || c == 'J' || c == 'T' || c == 'i' || c == 'I') {
            const char *n0 = f;
            size_t argn = read_size_arg(L, &f, fe);
            if (f > n0 && !p_size_ok(L, argn)) return wb_lv_nil();
            size_t sz = p_intsize(c, argn);
            if (!p_align_ok(L, sz, st.maxalign)) return wb_lv_nil();
            st.off = align_next(st.off, st.maxalign ? (sz < (size_t)st.maxalign ? sz : (size_t)st.maxalign) : 1);
            if (st.off + sz > slen) { failed = 1; break; }
            /* A field wider than 8 bytes only fits a Lua integer when its extra
             * bytes are zero (unpackint's check): unpack("<I9", "\0"*8.."\1")
             * raises "%d-byte integer does not fit into Lua Integer"
             * (tpack.lua:89). */
            uint64_t u = getint(src + st.off, sz, st.little);
            if (sz > sizeof(uint64_t)) {
                /* The extra bytes must be a consistent sign extension of the low
                 * 64 bits: unpack("i16", "\xff"*16) is -1, but "\xff"*8 ..
                 * "\0"*8 does not fit (tpack.lua:61-90, measured against the
                 * reference). */
                int issigned = !(c == 'B' || c == 'H' || c == 'L' || c == 'J' || c == 'I' || c == 'T');
                unsigned char want = (issigned && ((u >> 63) & 1u)) ? 0xFFu : 0x00u;
                size_t extra = sz - sizeof(uint64_t);
                const unsigned char *base = src + st.off + (st.little ? sizeof(uint64_t) : 0);
                for (size_t k = 0; k < extra; k++)
                    if (base[k] != want) {
                        wb_lv_error(L, "%d-byte integer does not fit into Lua Integer", (int)sz);
                        return wb_lv_nil();
                    }
            }
            st.off += sz;
            if (c == 'B' || c == 'H' || c == 'L' || c == 'J' || c == 'I' || c == 'T')
                out[no++] = wb_lv_integer((int64_t)u);
            else out[no++] = wb_lv_integer(sgnextend(u, sz));
            continue;
        }
        if (c == 'f' || c == 'd' || c == 'n') {
            size_t sz = (c == 'f') ? 4 : 8;
            st.off = align_next(st.off, st.maxalign ? (sz < (size_t)st.maxalign ? sz : (size_t)st.maxalign) : 1);
            if (st.off + sz > slen) { failed = 1; break; }
            double dv;
            if (sz == 4) {
                float fv; memcpy(&fv, src + st.off, 4);
                if (!st.little) { unsigned char q[4]; memcpy(q, src + st.off, 4); for (int k = 0; k < 2; k++) { unsigned char t = q[k]; q[k] = q[3-k]; q[3-k] = t; } memcpy(&fv, q, 4); }
                dv = fv;
            } else {
                double qv; memcpy(&qv, src + st.off, 8);
                if (!st.little) { unsigned char q[8]; memcpy(q, src + st.off, 8); for (int k = 0; k < 4; k++) { unsigned char t = q[k]; q[k] = q[7-k]; q[7-k] = t; } memcpy(&qv, q, 8); }
                dv = qv;
            }
            st.off += sz;
            out[no++] = wb_lv_number(dv);
            continue;
        }
        if (c == 'z') {
            if (st.off >= slen) { failed = 1; break; }
            const unsigned char *end = (const unsigned char *)memchr(src + st.off, 0, slen - st.off);
            if (!end) {
                wb_lv_error(L, "unfinished string for format 'z'");
                return wb_lv_nil();
            }
            size_t l = (size_t)(end - (src + st.off));
            out[no++] = wb_lv_strl(wb_lv_intern(L, (const char *)src + st.off, l), l);
            st.off += l + 1;
            continue;
        }
        if (c == 'c') {
            const char *cn0 = f;
            size_t sz = read_size_arg(L, &f, fe);
            if (f == cn0) { wb_lv_error(L, "missing size for format option 'c'"); return wb_lv_nil(); }
            if (st.off + sz > slen) { failed = 1; break; }
            out[no++] = wb_lv_strl(wb_lv_intern(L, (const char *)src + st.off, sz), sz);
            st.off += sz;
            continue;
        }
        if (c == 's') {
            size_t pfb = read_size_arg(L, &f, fe);
            if (pfb && !p_size_ok(L, pfb)) return wb_lv_nil();
            if (!pfb) pfb = sizeof(size_t);
            if (st.off + pfb > slen) { failed = 1; break; }
            uint64_t l = getint(src + st.off, pfb, st.little);
            st.off += pfb;
            if (st.off + (size_t)l > slen) { failed = 1; break; }
            out[no++] = wb_lv_strl(wb_lv_intern(L, (const char *)src + st.off, (size_t)l), (size_t)l);
            st.off += (size_t)l;
            continue;
        }
        failed = 1;
    }
    /* a truncated subject is an ERROR, not a short result list: unpack("c5",
     * "abcd") raises "data string too short" (tpack.lua:218) */
    if (failed) {
        wb_lv_error(L, "data string too short");
        return wb_lv_nil();
    }
    out[no++] = wb_lv_integer((int64_t)st.off + 1);   /* next read position */
    return wb_lv_multi_value(L, out, no);
}

static wb_lv_value s_packsize(wb_lv *L, wb_lv_value *a, int n) {
    if (n < 1 || a[0].t != WB_LV_STR) { wb_lv_error(L, "bad argument #1 to 'string.packsize'"); return wb_lv_nil(); }
    const char *f = a[0].as.s; const char *fe = f + a[0].slen;
    pstate st; st.off = 0; st.little = 1; st.maxalign = 0; st.err = 0;
    while (f < fe) {
        char c = *f++;
        if (c == ' ' || c == '\t' || c == '\n') continue;
        size_t optarg = 0;
        size_t sz;
        if (c == '<' || c == '>' || c == '=') { little_skip: st.little = (c != '>') ? 1 : 0; continue; }
        if (c == '!') { const char *b0 = f; st.maxalign = (int)read_size_arg(L, &f, fe); if (f == b0) st.maxalign = 1; continue; }
        if (c == 'X') {
            size_t al = p_align_for_x(L, &f, fe, st.maxalign);
            if (!al) {
                if (!L->has_err) wb_lv_error(L, "invalid next option for option 'X'");
                return wb_lv_nil();
            }
            st.off = align_next(st.off, al);
            continue;
        }
        if (c == 'x') { st.off++; continue; }
        if (c == 'z' || c == 's') { wb_lv_error(L, "bad argument #1 to 'string.packsize' (variable-length format)"); return wb_lv_nil(); }
        sz = 0;
        switch (c) {
        case 'b': case 'B': sz = 1; break;
        case 'h': case 'H': sz = 2; break;
        case 'l': case 'L': sz = 4; break;
        case 'j': case 'J': case 'T': sz = sizeof(int64_t); break;
        case 'i': case 'I': {
            const char *n0 = f;
            sz = read_size_arg(L, &f, fe);
            if (f > n0 && !p_size_ok(L, sz)) return wb_lv_nil();
            if (!sz) sz = 4;
            break;
        }
        case 'f': sz = 4; break;
        case 'd': case 'n': sz = 8; break;
        case 'c': {
            const char *cn0 = f;
            sz = read_size_arg(L, &f, fe);
            if (f == cn0) { wb_lv_error(L, "missing size for format option 'c'"); return wb_lv_nil(); }
            break;
        }
        default: wb_lv_error(L, "invalid format option '%c' to 'string.packsize'", c); return wb_lv_nil();
        }
        if (c == 'i' || c == 'I' || c == 'b' || c == 'B' || c == 'h' || c == 'H' || c == 'l' || c == 'L' ||
            c == 'j' || c == 'J' || c == 'T' || c == 'f' || c == 'd' || c == 'n') {
            if (!p_align_ok(L, sz, st.maxalign)) return wb_lv_nil();
            st.off = align_next(st.off, st.maxalign ? (sz < (size_t)st.maxalign ? sz : (size_t)st.maxalign) : 1);
        }
        st.off += sz;
        /* the total must fit an int: "format result too large" (tpack.lua:140) */
        if (st.off > (size_t)INT_MAX) {
            wb_lv_error(L, "format result too large");
            return wb_lv_nil();
        }
    }
    return wb_lv_integer((int64_t)st.off);
}

/* --------------------------------------------------------- registration */

/* Every string function takes a string (or a number, which Lua converts) as its
 * subject. PUC words the failure by how it was called: a method call names the
 * receiver ("calling 'sub' on bad self"), a plain call names the argument. */
static void check_str_arg(wb_lv *L, wb_lv_value *a, int n, const char *fallback, int arg) {
    if (arg <= n) {
        wb_lv_value v = a[arg - 1];
        if (v.t == WB_LV_STR || v.t == WB_LV_INT || v.t == WB_LV_NUM) return;
    } else {
        return;                                  /* let the function report arity */
    }
    const char *nm = cfname_lookup(L, L->cur_cf);
    if (!nm) nm = fallback;
    if (arg == 1 && L->pending_what && !strcmp(L->pending_what, "method"))
        wb_lv_error(L, "calling '%s' on bad self (string expected, got %s)",
                    L->pending_name ? L->pending_name : nm, wb_lv_type_name_of(a[0]));
    wb_lv_error(L, "bad argument #%d to '%s' (string expected, got %s)",
                argnum(L, arg), nm, wb_lv_type_name_of(a[arg - 1]));
}

static wb_lv_value cfn_len(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "len", 1); return s_len(L, a, n); }
static wb_lv_value cfn_sub(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "sub", 1); return s_sub(L, a, n); }
static wb_lv_value cfn_rep(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "rep", 1); return s_rep(L, a, n); }
static wb_lv_value cfn_upper(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "upper", 1); return s_upper(L, a, n); }
static wb_lv_value cfn_lower(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "lower", 1); return s_lower(L, a, n); }
static wb_lv_value cfn_reverse(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "reverse", 1); return s_reverse(L, a, n); }
static wb_lv_value cfn_byte(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "byte", 1); return s_byte(L, a, n); }
static wb_lv_value cfn_char(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "char", 1); return s_char(L, a, n); }
static wb_lv_value cfn_format(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "format", 1); return s_format(L, a, n); }
static wb_lv_value cfn_find(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "find", 1); return s_find(L, a, n); }
static wb_lv_value cfn_match(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "match", 1); return s_match(L, a, n); }
static wb_lv_value cfn_gmatch(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "gmatch", 1); return s_gmatch(L, a, n); }
static wb_lv_value cfn_gsub(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "gsub", 1); return s_gsub(L, a, n); }
static wb_lv_value cfn_pack(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "pack", 1); return s_pack(L, a, n); }
static wb_lv_value cfn_unpack(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "unpack", 1); return s_unpack(L, a, n); }
static wb_lv_value cfn_packsize(wb_lv *L, wb_lv_value *a, int n, void *ud) { (void)ud; check_str_arg(L, a, n, "packsize", 1); return s_packsize(L, a, n); }

/* string.dump: a PUC-compatible HEADER around a Wua-private body.
 *
 * Wua has no bytecode of its own to serialise, so the body is the closure itself
 * (plus a checksum). The header is what Lua 5.4's own tests inspect byte by byte:
 * calls.lua builds `header` from string.pack("c4BBc6BBB", ...) and also unpacks the
 * LUAC_INT / LUAC_NUM sentinels right after it. Getting those bytes right is what
 * makes `string.sub(c, 1, #header) == header` and the corruption tests meaningful;
 * everything after the sentinels is our own (documented) format.
 */
static const unsigned char wb_dump_hdr[15] = {
   0x1b, 'L', 'u', 'a', 0x54, 0x00, 0x19, 0x93, '\r', '\n', 0x1a, '\n', 4, 8, 8
};
static const unsigned char wb_dump_body_magic[5] = { 'W', 'u', 'a', 'D', '1' };

static wb_lv_value cfn_dump(wb_lv *L, wb_lv_value *a, int n, void *ud) {
    (void)n; (void)ud;
    if (n < 1 || a[0].t != WB_LV_FUNCTION) {
        wb_lv_error(L, "bad argument #1 to 'dump' (function expected)");
        return wb_lv_nil();
    }
    int strip = (n >= 2 && wb_lv_truthy(a[1]));
    wb_lv_func *fp = a[0].as.fn;
    /* A compiled closure dumps its PROTO TREE (item 442: this used to write the live
     * pointer, so a dump meant nothing outside the process and the reloaded closure
     * had no bytecode). An AST-only closure still needs the stanza below. */
    /* A closure created at RUNTIME from an uncompiled body (anything reached through
     * `load()` of a text chunk, or a closure on the AST executor) has no proto yet, so
     * compile it here -- the serialiser needs a proto tree. The closure's own upnames
     * are pre-seeded so its upvalue references resolve without a parent scope. */
    bc_proto *dumpme = fp->bc;
    if (!dumpme && fp->body) {
        bc_proto *cp2 = NULL;
        if (wb_lv_bc_compile_up(L, fp->body, fp->params, fp->nparams,
                                fp->upname, fp->nup,
                                fp->name ? fp->name : "=(dump)", fp->isvararg, &cp2) == 1)
            dumpme = cp2;
    }
    if (dumpme) {
        unsigned char *body = NULL; size_t bn = 0;
        if (wb_lv_bc_serialize_strip(L, dumpme, strip, &body, &bn) != 0 || !body) {
            wb_lv_error(L, "unable to dump given function");
            return wb_lv_nil();
        }
        size_t total = 15 + 8 + 8 + 5 + 1 + 4 + bn;
        unsigned char *buf = (unsigned char *)malloc(total);
        if (!buf) { free(body); wb_lv_error(L, "unable to dump given function"); return wb_lv_nil(); }
        size_t o = 0;
        memcpy(buf + o, wb_dump_hdr, 15); o += 15;
        int64_t li = 0x5678; memcpy(buf + o, &li, 8); o += 8;
        double ln = 370.5;   memcpy(buf + o, &ln, 8); o += 8;
        memcpy(buf + o, "WuaB1", 5); o += 5;
        buf[o++] = (unsigned char)(strip ? 'S' : 'P');
        uint32_t bl = (uint32_t)bn; memcpy(buf + o, &bl, 4); o += 4;
        memcpy(buf + o, body, bn); o += bn;
        free(body);
        wb_lv_value r; r.t = WB_LV_STR;
        r.as.s = wb_lv_intern(L, (const char *)buf, o); r.slen = (unsigned)o;
        free(buf);
        return r;
    }
    unsigned char buf[15 + 8 + 8 + 5 + 1 + 4 + 8 + 4];
    size_t o = 0;
    memcpy(buf + o, wb_dump_hdr, 15); o += 15;
    int64_t li = 0x5678;
    memcpy(buf + o, &li, 8); o += 8;                  /* LUAC_INT sentinel */
    double ln = 370.5;
    memcpy(buf + o, &ln, 8); o += 8;                  /* LUAC_NUM sentinel */
    memcpy(buf + o, wb_dump_body_magic, 5); o += 5;
    buf[o++] = (unsigned char)(strip ? 'S' : 'P');
    uint32_t plen = 8;
    memcpy(buf + o, &plen, 4); o += 4;
    memcpy(buf + o, &fp, 8); o += 8;
    uint32_t sum = 0;
    for (size_t k = 0; k < 18; k++) sum = sum * 31u + (unsigned char)buf[31 + k];
    memcpy(buf + o, &sum, 4); o += 4;
    wb_lv_value r; r.t = WB_LV_STR;
    r.as.s = wb_lv_intern(L, (const char *)buf, o); r.slen = (unsigned)o;
    return r;
}

void wb_lv_register_string(wb_lv *L) { cfname_prefix = "string.";
    wb_lv_table *t = wb_lv_table_new(L, 0, 16);
    wb_lv_set_global(L, "string", (wb_lv_value){.t = WB_LV_TABLE, .as.tab = t});

#define S(name, fn) { wb_lv_value v; v.t = WB_LV_CFUNCTION; v.as.cf = wb_lv_cf_make(L, fn, NULL); \
    wb_lv_table_set(L, t, wb_lv_str(name), v); cfname_set2(L, (void *)(fn), NULL, name); }
    S("len", cfn_len);
    S("sub", cfn_sub);
    S("rep", cfn_rep);
    S("dump", cfn_dump);
    S("upper", cfn_upper);
    S("lower", cfn_lower);
    S("reverse", cfn_reverse);
    S("byte", cfn_byte);
    S("char", cfn_char);
    S("format", cfn_format);
    S("find", cfn_find);
    S("match", cfn_match);
    S("gmatch", cfn_gmatch);
    S("gsub", cfn_gsub);
    S("pack", cfn_pack);
    S("unpack", cfn_unpack);
    S("packsize", cfn_packsize);
#undef S

    /* the string metatable: string lib functions are methods on strings */
    wb_lv_table *mt = wb_lv_table_new(L, 0, 2);
    L->string_meta = mt;
    wb_lv_value idx; idx.t = WB_LV_TABLE; idx.as.tab = t;
    wb_lv_table_set(L, mt, wb_lv_str("__index"), idx);
}
