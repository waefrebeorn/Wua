/*
 * wb_lv_script_test.c -- drive engine-style bindings through wb_lv.
 *
 * Proves the VM meets the gamemode contract: a `wb` table of host functions
 * (spawn/count as cfn) is set as a global; a gamemode script runs and uses
 * them; step() is fetched and invoked via wb_lv_call.
 */
#include "wb_lv.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; printf("FAIL: %s (line %d)\n", msg, __LINE__); } } while (0)

typedef struct { int count; } entreg;

static wb_lv_value cfn_spawn(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)L; (void)args; (void)n;
    entreg *eg = (entreg *)ud;
    eg->count++;
    return wb_lv_number(eg->count);   /* handle id */
}
static wb_lv_value cfn_count(wb_lv *L, wb_lv_value *args, int n, void *ud) {
    (void)L; (void)args; (void)n;
    entreg *eg = (entreg *)ud;
    return wb_lv_number(eg->count);
}

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = malloc(n + 1); if (!b) { fclose(f); return NULL; }
    size_t got = fread(b, 1, n, f); b[got] = 0; fclose(f);
    return b;
}

int main(void) {
    entreg reg = {0};

    wb_lv *L = wb_lv_new();

    /* build the wb.* API as a table of cfn fields, set as global "wb" */
    {
        wb_lv_value wb;
        wb.t = WB_LV_TABLE; wb.as.tab = wb_lv_table_new(L, 0, 2);
        wb_lv_value spawn, cnt;
        spawn.t = WB_LV_CFUNCTION; spawn.as.cf.f = cfn_spawn; spawn.as.cf.ud = &reg;
        cnt.t   = WB_LV_CFUNCTION; cnt.as.cf.f   = cfn_count; cnt.as.cf.ud   = &reg;
        wb_lv_table_set(L, wb.as.tab, wb_lv_str(wb_lv_intern(L,"spawn",5)), spawn);
        wb_lv_table_set(L, wb.as.tab, wb_lv_str(wb_lv_intern(L,"count",5)), cnt);
        wb_lv_set_global(L, "wb", wb);
    }

    char *src = slurp("games/gamemode_demo.lua");
    CHECK(src != NULL, "gamemode file loaded");
    if (!src) { printf("=== LV-SCRIPT TESTS: %d pass, %d fail ===\n", g_pass, g_fail); return 1; }

    const char *err = wb_lv_run(L, src, "gamemode_demo");
    CHECK(err == NULL, "gamemode compiled + ran without error");

    CHECK(reg.count == 2, "gamemode spawned its 2 load-time mobs via wb.spawn");

    /* fetch and drive step() from C (the engine loop contract) */
    wb_lv_value step = wb_lv_get_global(L, "step");
    CHECK(step.t == WB_LV_FUNCTION, "step() is a callable Lua function");
    for (int i = 0; i < 30; i++) {
        wb_lv_value dt = wb_lv_number(1.0/60.0);
        wb_lv_call(L, step, &dt, 1);
    }

    CHECK(reg.count == 2, "deterministic gamemode did not spawn during step");

    /* Wua math improvements (docs/math.md): deterministic PRNG + extensions.
     * These are intentionally MORE than Lua 5.4 and are feature-detected. */
    {
        const char *s =
            "math.randomseed(7)\n"
            "local a = math.random()\n"
            "math.randomseed(7)\n"
            "local b = math.random()\n"
            "c1 = a == b\n"
            "c2 = math.random(100) >= 1 and math.random(100) <= 100\n"
            "c3 = math.clamp(9,0,5) == 5 and math.clamp(-1,0,5) == 0\n"
            "c4 = math.sign(-2) == -1 and math.sign(4) == 1 and math.sign(0) == 0\n"
            "c5 = math.lerp(0,10,0.5) == 5\n"
            "c6 = math.round(2.5) == 3 and math.round(-2.5) == -3\n"
            "c7 = math.map(0.5,0,1,10,20) == 15 and math.between(2,1,3)\n"
            "c8 = wua.deterministic_random == true and #wua.extensions == 6\n";
        const char *e2 = wb_lv_run(L, s, "wua_math");
        CHECK(e2 == NULL, "Wua math extensions compiled + ran");
        if (!e2) {
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "c1")), "math.random reproducible across reseed");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "c2")), "math.random(m) in [1,m]");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "c3")), "math.clamp extension");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "c4")), "math.sign extension");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "c5")), "math.lerp extension");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "c6")), "math.round extension");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "c7")), "math.map/between extensions");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "c8")), "wua feature table present");
        }
    }

    /* Lua 5.4 parity checks added with the second official-suite pass: each one
     * is a behaviour the official suite asserts and Wua used to get wrong. */
    {
        const char *s =
            "p1 = select(2, utf8.len('abc\\xE3def')) == 4\n"
            "p2 = utf8.len('abc\\xE3def') == nil\n"
            "p3 = utf8.len('h\\xC3\\xA9llo') == 5\n"
            "p4 = utf8.len('\\xC0\\x80') == nil\n"
            "p5 = not pcall(string.format, '%d', 3.5)\n"
            "p6 = string.format('%d', 3.0) == '3'\n"
            "p7 = string.format('%a', 1.0) == '0x1p+0'\n"
            "p8 = string.format('%.3a', 0.5) == '0x1.000p-1'\n"
            "p9 = type(coroutine.running()) == 'thread'\n"
            "p10 = select(2, coroutine.running()) == true\n"
            "p11 = not coroutine.resume(coroutine.running())\n"
            "p12 = coroutine.status(coroutine.running()) == 'running'\n"
            "p13 = tostring(coroutine.running()):match('^thread') ~= nil\n"
            "p14 = not pcall(coroutine.close, coroutine.running())\n";
        const char *e3 = wb_lv_run(L, s, "lua54_parity");
        CHECK(e3 == NULL, "Lua 5.4 parity probes compiled + ran");
        if (!e3) {
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "p1")),  "utf8.len reports the invalid byte position");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "p2")),  "utf8.len returns nil on a bad lead byte");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "p3")),  "utf8.len counts valid 2-byte characters");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "p4")),  "utf8.len rejects overlong encodings");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "p5")),  "%d rejects a non-integral float");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "p6")),  "%d accepts an integral float");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "p7")),  "%a prints the shortest form");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "p8")),  "%a honours an explicit precision");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "p9")),  "coroutine.running() is a thread");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "p10")), "coroutine.running() reports ismain");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "p11")), "resume(main) returns false, not an error");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "p12")), "status(main) is 'running'");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "p13")), "tostring(thread) says thread");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "p14")), "close(main) raises");
        }
    }

    /* utf8 conformance, pinned from a differential matrix against lua54ref:
     * each probe is a case where Wua used to disagree with Lua 5.4. */
    {
        const char *s =
            "u1 = utf8.offset('alo', 2, 3) == 4\n"
            "u2 = utf8.offset('alo', 4, 1) == 4\n"
            "u3 = utf8.offset('alo', -4) == nil\n"
            "u4 = utf8.offset('alo', 0, 2) == 2\n"
            "u5 = utf8.offset('h\\xC3\\xA9llo', 3, 1) == 4\n"
            "u6 = not pcall(utf8.offset, 'alo', 1, 5)\n"
            "u7 = not pcall(utf8.offset, 'h\\xC3\\xA9', 1, 3)\n"
            "u8 = not pcall(utf8.codepoint, 'a\\xFF', 1, 2)\n"
            "u9 = not pcall(function() for c in utf8.codes('ab\\xFF') do end end)\n"
            "u10 = not pcall(utf8.len, 'abc', 5)\n"
            "u11 = not pcall(utf8.len, 'abc', -4)\n"
            "u12 = utf8.len('abc', 4) == 0\n"
            "u13 = not pcall(utf8.codepoint, 'abc', 4)\n"
            "u14 = utf8.codepoint('\\xF0\\x9F\\x98\\x80') == 128512\n"
            "u15 = utf8.len('\\xED\\xA0\\x80', 1, -1, true) == 1\n"
            "u16 = utf8.len('\\xED\\xA0\\x80') == nil\n";
        const char *eu = wb_lv_run(L, s, "utf8_parity");
        CHECK(eu == NULL, "utf8 parity probes compiled + ran");
        if (!eu) {
            const char *names[] = {"offset walks past the end","offset clamps at len+1",
                "offset negative out of range is nil","offset 0 finds the containing char",
                "offset counts multibyte as one","len positional bound raises (arg 2)",
                "offset continuation byte raises","codepoint malformed byte raises",
                "utf8.codes malformed byte raises","utf8.len start bound raises",
                "utf8.len negative start bound raises","utf8.len(len+1) is 0",
                "codepoint end bound raises (arg 3)","codepoint decodes a 4-byte character",
                "nonstrict accepts a surrogate","strict rejects a surrogate"};
            for (int i = 1; i <= 16; i++) {
                char key[8]; snprintf(key, sizeof key, "u%d", i);
                CHECK(wb_lv_truthy(wb_lv_get_global(L, key)), names[i-1]);
            }
        }
    }

    /* Weak tables and automatic collection. closure.lua's `while x[1] do ...
     * end` waits for the collector to drop a weak value; Wua collected only
     * when a script asked, so that loop could never end (it hung the suite at
     * 300 s). These four probes pin the behaviour without the 1000-closure
     * fixture the suite uses. */
    {
        const char *s =
            "w1 = (function()\n"
            "  local x = {[1] = {}}\n"
            "  setmetatable(x, {__mode = 'v'})\n"
            "  local i = 0\n"
            /* `1 .. 2 .. 3` is CONSTANT: a compiler that folds it allocates nothing, so the
             * collector never runs and the weak value is never dropped -- PUC itself returns
             * false for this probe, and so does the VM. The AST evaluator folded nothing, so
             * it collected and returned true, which is why this test used to pass here and
             * disagreed with the reference. Concatenating the loop counter keeps the probe
             * about implicit collection, which is what it says it is about. */
            "  while x[1] and i < 500000 do local s = 1 .. i; i = i + 1 end\n"
            "  return x[1] == nil\n"
            "end)()\n"
            "w2 = (function()\n"
            "  local y = {[1] = {}}\n"
            "  local i = 0\n"
            "  while i < 200000 do local s = 1 .. 2 .. 3; i = i + 1 end\n"
            "  return y[1] ~= nil\n"
            "end)()\n"
            "w3 = (function()\n"
            "  local z = {[1] = {}}\n"
            "  setmetatable(z, {__mode = 'v'})\n"
            "  collectgarbage()\n"
            "  return z[1] == nil\n"
            "end)()\n"
            "w4 = (function()\n"
            "  local k = {}\n"
            "  local t = {}\n"
            "  setmetatable(t, {__mode = 'k'})\n"
            "  t[k] = 'v'\n"
            "  k = nil\n"
            "  collectgarbage()\n"
            "  local n, found = 0, false\n"
            "  for kk, vv in pairs(t) do n = n + 1; found = true end\n"
            "  return n == 0 and not found\n"
            "end)()\n";
        const char *eg = wb_lv_run(L, s, "weak_tables");
        CHECK(eg == NULL, "weak-table probes compiled + ran");
        if (!eg) {
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "w1")),
                  "a weak value disappears without an explicit collectgarbage()");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "w2")),
                  "a strong entry survives the same garbage");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "w3")),
                  "collectgarbage() clears a weak value immediately");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "w4")),
                  "a weak KEY is cleared when the key becomes unreachable");
        }
    }

    /* Exact int/float comparison. Going through double made
     * math.maxinteger == math.maxinteger + 0.0 true (both round to 2^63) where
     * Lua says false, which is what constructs.lua:166 trips over. */
    {
        const char *s =
            "n1 = math.maxinteger ~= math.maxinteger + 0.0\n"
            "n2 = 1 == 1.0 and not (2 ~= 2.0)\n"
                        "n3 = 3 < 3.5 and 3.5 > 3 and 3 <= 3.0 and 3 >= 3.0\n"
            "n4 = (2^53) == (2^53 + 0.0) and ((2^53+1) == ((2^53+1) + 0.0))\n"
            "local z = 0/0\n"
            "n5 = not (z == z) and not (z < 1) and not (z <= z) and (z ~= z)\n"
            "n6 = math.mininteger < -0.0 and math.maxinteger > 0.0\n"
            "n7 = 1e300 > math.maxinteger and -1e300 < math.mininteger\n"
            "n8 = (3.5 < 4) and not (3.5 < 3) and (4.5 > 4)\n";
        const char *en = wb_lv_run(L, s, "num_compare");
        CHECK(en == NULL, "numeric comparison probes compiled + ran");
        if (!en) {
            const char *names[] = {"maxinteger != maxinteger+0.0","int/float equality",
                "int/float ordering","2^53 boundary","NaN compares false",
                "minint/maxint against zero","float beyond int64 range",
                "non-integral float ordering"};
            for (int i = 1; i <= 8; i++) {
                char key[8]; snprintf(key, sizeof key, "n%d", i);
                CHECK(wb_lv_truthy(wb_lv_get_global(L, key)), names[i-1]);
            }
        }
    }

    /* A local declared without a value must exist. Environments are tables and
     * wb_lv_table_set(x, k, nil) deletes k, so `local a` used to register
     * nothing: reads fell through to the global and writes went there too
     * (constructs.lua:166 printed 3 and left _G.a == 3). */
    {
        const char *s =
            "local a; a = 3; local a = nil; r1 = a\n"
            "local e; e = 3; local e = nil; r2 = (e == nil and _G.e == nil)\n"
            "local function f() local d; d = 3; local d = nil; return d end\n"
            "r3 = (f() == nil)\n"
            "local b = 0; b = 3; local b; r4 = (b == nil)\n"
            "local c; c = 3; local c = 7; r5 = (c == 7)\n";
        const char *en = wb_lv_run(L, s, "nil_locals");
        CHECK(en == NULL, "nil-local probes compiled + ran");
        if (!en) {
            CHECK(wb_lv_get_global(L, "r1").t == WB_LV_NIL, "redeclared nil local shadows the earlier one");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "r2")), "a nil local does not leak to _G");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "r3")), "nil local inside a function");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "r4")), "local after assignment still starts nil");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "r5")), "redeclaration with a value wins");
        }
    }

    /* repeat's `until` condition is scoped INSIDE the body. */
    {
        const char *s =
            "local n = 0\n"
            "repeat local x = 1; n = n + 1 until x + n > 2\n"
            "rp1 = n\n"
            "local k = 0\n"
            "repeat k = k + 1; local y = k; if k == 3 then break end until false\n"
            "rp2 = k\n";
        const char *en = wb_lv_run(L, s, "repeat_scope");
        CHECK(en == NULL, "repeat-scope probes compiled + ran");
        if (!en) {
            CHECK(wb_lv_get_global(L, "rp1").t == WB_LV_INT && wb_lv_get_global(L, "rp1").as.i == 2,
                  "until sees the body's local (two iterations)");
            CHECK(wb_lv_get_global(L, "rp2").t == WB_LV_INT && wb_lv_get_global(L, "rp2").as.i == 3,
                  "break inside repeat exits the loop");
        }
    }

    /* load(chunk, name, mode, env) and debug.getupvalue's _ENV. */
    {
        const char *s =
            "local c = {a = 7}\n"
            "local f = load('return a', nil, nil, c)\n"
            "le1 = (f() == 7)\n"
            "local g = load('b = 5', nil, nil, c)\n"
            "g()\n"
            "le2 = (c.b == 5 and _G.b == nil)\n"
            "local nm, ev = debug.getupvalue(load('x=1'), 1)\n"
            "le3 = (nm == '_ENV' and ev == _G)\n"
            "local _, ev2 = debug.getupvalue(f, 1)\n"
            "le4 = (ev2 == c)\n";
        const char *en = wb_lv_run(L, s, "load_env");
        CHECK(en == NULL, "load-env probes compiled + ran");
        if (!en) {
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "le1")), "load's env is read as _ENV");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "le2")), "a write lands in the given env, not _G");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "le3")), "getupvalue reports _ENV == _G by default");
            CHECK(wb_lv_truthy(wb_lv_get_global(L, "le4")), "getupvalue reports the env load was given");
        }
    }

    free(src);
    wb_lv_free(L);
    printf("\n=== LV-SCRIPT TESTS: %d pass, %d fail ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
