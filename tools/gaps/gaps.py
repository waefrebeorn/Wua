#!/usr/bin/env python3
"""Differential gap hunt: run the same tiny Lua program under the reference
(lua54ref.exe, PUC 5.4.8) and under Wua (build/wf.exe), and record every
divergence as a numbered gap.

Usage:  python3 build/gaps.py [outfile]
Each probe prints one deterministic line; a probe that errors is recorded with
its error text from both runtimes, because "raises here, not there" is a gap
too.
"""
import os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REF = os.path.join(ROOT, "lua54ref.exe")
WUA = os.path.join(ROOT, "build", "wf.exe")

def run(exe, code):
    # The runtimes are native Windows executables: a POSIX /tmp path is not
    # visible to them, so the probe file lives in the repo's build dir.
    path = os.path.join(ROOT, "build", "probe.lua")
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(code)
    try:
        r = subprocess.run([exe, path], capture_output=True, text=True, timeout=20)
        return (r.returncode, r.stdout, r.stderr)
    except subprocess.TimeoutExpired:
        return (-99, "", "TIMEOUT")

# Probes are generated: each one prints exactly one line so differences are
# obvious and countable.
probes = []

def add(name, code):
    probes.append((name, code))

# --- string.format: every conversion, with and without flags/width -------------
fmts = ["%d", "%5d", "%-5d", "%05d", "%x", "%X", "%o", "%c", "%s", "%10s", "%-10s",
        "%q", "%a", "%A", "%f", "%.2f", "%g", "%e", "%10.2f", "%d %s", "%5.2f|%s"]
for f in fmts:
    add("fmt " + f, 'print(string.format(%s, 42, "ab", 3.5))' % repr(f))
add("fmt intonly", 'print(string.format("%d", 3.5))')
add("fmt badspec", 'print(pcall(string.format, "%q %q", 1, 2))')
add("fmt missingarg", 'print(pcall(string.format, "%d %d", 1))')
add("fmt pct", 'print(pcall(string.format, "100%%"))')

# --- string library ----------------------------------------------------------
add("sub neg", 'print(string.sub("hello", -3))')
add("sub oob", 'print(string.sub("hello", 0, 99))')
add("byte neg", 'print(string.byte("hello", -1))')
add("byte none", 'print(select("#", string.byte("abc", 5, 1)))')
add("find plain", 'print(string.find("hello", "LL", 1, true))')
add("find init", 'print(string.find("aaa", "a", 2))')
add("gmatch empty", 'print(select("#", for_i))' if False else 'local n=0 for _ in string.gmatch("abc","") do n=n+1 end print(n)')
add("gsub count", 'print(select(2, string.gsub("hello", "l", "L")))')
add("gsub fn", 'print(string.gsub("hello", "(%a)", string.upper))')
add("gsub table", 'print(string.gsub("hello", {l="L"}, ""))')
add("len embedded", 'print(#("a\\0b"))')
add("rep", 'print(string.rep("ab", 3, "-"))')
add("reverse", 'print(string.reverse("ab\\0c"))')
add("char", 'print(string.char(65, 66, 0))')
add("codepoint", 'print(string.codepoint("a\\u{1F600}"))' if False else 'print(utf8.codepoint("a\\u{1F600}"))')
add("utf8 len", 'print(utf8.len("a\\u{1F600}bc"))')
add("utf8 offset", 'print(utf8.offset("a\\u{1F600}bc", 3))')
add("utf8 bad", 'print(pcall(utf8.len, "a\\xffb"))')

# --- table library -----------------------------------------------------------
add("concat sep", 'print(table.concat({"a","b"}, "-"))')
add("concat nuls", 'print(#table.concat({"a","\\0b"}, "-"))')
add("insert pos", 'local t={1,2,3} table.insert(t, 2, 9) print(table.concat(t,","))')
add("insert bad", 'print(pcall(table.insert, {}, 2, 3, 4))')
add("remove pos", 'local t={1,2,3} print(table.remove(t, 1), table.concat(t,","))')
add("remove oob", 'local t={1,2,3} print(table.remove(t, 99), table.concat(t,","))')
add("sort cmp", 'local t={3,1,2} table.sort(t, function(a,b) return a>b end) print(table.concat(t,","))')
add("sort invalid", 'print(pcall(table.sort, {1,2,3}, function(a,b) return true end))')
add("move", 'local t={1,2,3} local d={} table.move(t, 1, 2, 3, d) print(table.concat(d,","))')
add("unpack empty", 'print(select("#", table.unpack({})))')
add("pack unpack", 'local b = string.pack("i4 s4", 256, "ab") print(string.packsize("i4 s4"), #b, string.unpack("i4 s4", b))')

# --- math --------------------------------------------------------------------
add("fmod", 'print(math.fmod(-7,3), math.modf(3.7)[1], math.modf(3.7)[2])')
add("maxmin", 'print(math.max(1,5,3), math.min(1,5,3))')
add("tointeger", 'print(math.tointeger(3.0), math.tointeger(3.5), math.tointeger("4"))')
add("floor float", 'print(math.floor(1e50), math.ceil(-1e50))')
add("random seed", 'math.randomseed(42) print(math.random(), math.random(1,6))')
add("huge", 'print(math.huge, -math.huge, 0/0)')
add("maxint", 'print(math.maxinteger, math.mininteger, math.maxinteger + 1)')
add("atan2", 'print(math.atan(1, 1), math.atan2(1, 0))')

# --- numbers / arithmetic ----------------------------------------------------
add("div int", 'print(7/2, 7//2, -7//2, 7%-2)')
add("overflow", 'print(math.maxinteger * 2)')
add("hex", 'print(0xFFFFFFFFFFFFFFFF, 0x1p4, 0x1.8p1)')
add("cmp exact", 'print(math.maxinteger == math.maxinteger + 0.0, 2**53 == 2**53 + 1.0)')
add("concat num", 'print("x" .. 1, 1 .. "x")')
add("len num", 'print(pcall(#, 5))')

# --- error handling ----------------------------------------------------------
add("pcall ret", 'print(select("#", pcall(error, "boom")))')
add("xpcall", 'print(pcall(xpcall, error, function(e) return "MH:"..e end, "boom"))')
add("assert nil", 'print(pcall(assert, nil, "nope"))')
add("tostring tbl", 'print(tostring(setmetatable({}, {__tostring=function() return "T" end})))')
add("tostring bad", 'print(pcall(tostring, setmetatable({}, {__tostring=function() return 5 end})))')
add("type nil", 'print(type(nil), type(true), type(1/0), type(struct) if false else type({}))')

# --- varargs / closures ------------------------------------------------------
add("vararg", 'local function t(...) print(select("#", ...), ...) end t(1,2,3)')
add("vararg empty", 'local function t(...) print(select("#", ...)) end t()')
add("tail call", 'local function a(x) return x+1 end local function b(x) return a(x) end print(b(1))')
add("closure upval", 'local function mk() local n=0 return function() n=n+1 return n end end local f=mk() f() f() print(f())')
add("goto", 'local i=0 ::lbl:: i=i+1 if i<3 then goto lbl end print(i)')

# --- metatables --------------------------------------------------------------
add("lt metamethod", 'local setmetatable=getmetatable local t={} setmetatable(t, {__lt=function(a,b) return a.v < b.v end}) t.v=2 local u={v=1} u.v=1 print(u < t)')
add("eq raw", 'local a, b = {}, {} print(a == b, a ~= b)')
add("index", 'local t = setmetatable({}, {__index=function(_,k) return "R:"..k end}) print(t.x, t["y"])')
add("newindex", 'local t = setmetatable({}, {__newindex=function(_,k,v) rawset(_2 or {}, k, v) end}) local proxy = setmetatable({}, __index=t) print(proxy)')

# --- coroutines --------------------------------------------------------------
add("co basic", 'local co = coroutine.create(function(a) coroutine.yield(a+1) return a+2 end) print(coroutine.resume(co, 10), coroutine.resume(co))')
add("co status", 'local co = coroutine.create(function() end) print(coroutine.status(co)) coroutine.resume(co) print(coroutine.status(co))')

# --- utf8 --------------------------------------------------------------------
add("utf8 charpattern", 'print(string.find("a\\u{1F600}", utf8.charpattern))')
add("utf8 codes", 'local n=0 for _ in utf8.codes("a\\u{1F600}") do n=n+1 end print(n)')
add("utf8 offset neg", 'print(utf8.offset("abc", -1))')
add("utf8 invalid", 'print(pcall(utf8.codepoint, "a\\xff"))')

# --- load / chunks -----------------------------------------------------------
add("load err", 'print(pcall(load, "function end"))')
add("load env", 'local t = {x=7} local f = load("return x", nil, "t", t) print(f())')
add("load binary", 'print(pcall(load, "\\27=1"))')

# --- second batch: pack/unpack, patterns, coroutines, metatables, integers ---
packf = ["b", "B", "h", "H", "i4", "I4", "i8", "I8", "f", "d", "n", "s", "z", "x", "c4"]
for pf in packf:
    add("pack " + pf, 'local b = string.pack("%s", 1) print(#b, select(1, string.unpack("%s", b)))' % (pf, pf))
add("packsiz multi", 'print(string.packsize("i4 i4"))')
add("packsiz var", 'print(pcall(string.packsize, "s4"))')
add("unpack init", 'local b = string.pack("i4 i4", 1, 2) print(select("#", string.unpack("i4 i4", b, 5)))')
add("unpack extra", 'local b = string.pack("i4", 7) print(select("#", string.unpack("i4 i4", b)))')
add("pack err", 'print(pcall(string.pack, "s4", 1))')
add("pack repeat", 'local b = string.pack("4c", "ab") print(#b, b)')

add("find cap", 'print(string.find("abc123", "(%a+)(%d+)"))')
add("find init neg", 'print(string.find("aaa", "a", -1))')
add("match cap", 'print(string.match("abc123", "(%d+)"))')
add("match nomatch", 'print(string.match("abc", "(%d+)"))')
add("gsub fn cap", 'print(string.gsub("abc", "(a)(b)", function(a, b) return a .. b .. "!" end))')
add("gsub empty repl", 'print(string.gsub("abc", "", "-"))')
add("gmax", 'print(string.gsub("abc", "(a)", function() return nil end))')
add("gsub table2", 'print(string.gsub("abc", "b", {b="X"}))')
add("sub empty", 'print(string.sub("abc", 2, 1))')
add("rep zero", 'print(string.rep("ab", 0))')
add("rep neg", 'print(pcall(string.rep, "a", -1))')
add("byte idx", 'print(string.byte("abc", 0))')
add("char 0", 'print(#string.char(0), string.byte(string.char(0)))')
add("fmt width str", 'print(string.format("[%10s]", "x"))')
add("fmt star", 'print(pcall(string.format, "%*d", 5, 7))')

add("sort stable", 'local t = {{1,"a"},{1,"b"},{0,"c"}} table.sort(t, function(a,b) return a[1] < b[1] end) print(t[1][2], t[2][2], t[3][2])')
add("sort empty", 'local t={} table.sort(t) print(#t)')
add("sort single", 'local t={1} table.sort(t) print(t[1])')
add("sort str", 'local t={"b","a","C"} table.sort(t) print(table.concat(t))')
add("sort numeric str", 'local t={"10","9","100"} table.sort(t) print(table.concat(t))')

add("co yield pcall", 'local co = coroutine.create(function() local ok, e = pcall(error, "x") coroutine.yield(ok, e) end) print(coroutine.resume(co))')
add("co wrap", 'local co = coroutine.wrap(function() return coroutine.yield(1) end) print(co())')
add("co close", 'local co = coroutine.create(function() while true do coroutine.yield() end end) coroutine.resume(co) print(coroutine.close(co))')
add("co dead", 'local co = coroutine.create(function() end) coroutine.resume(co) print(coroutine.resume(co))')

add("bit and", 'print(0xFF & 0x0F, ~0, ~1)')
add("bit shl", 'print(1 << 63, -1 >> 1, 1 >> 63)')
add("bit hex", 'print(0x7FFFFFFF | 0x80000000, 0xFFFFFFFFFFFFFFFF)')
add("int div", 'print(7//0, 7 % 0, math.tointeger(7//0))')
add("int mod", 'print(-7 % 3, 7 % -3, -7 // 3)')
add("float int", 'print(math.type(1.0), math.type(1), math.type(1//1))')
add("concat float", 'print(tostring(1.0), tostring(1e300), tostring(0/0))')

add("meta call", 'local t = setmetatable({}, {__call=function(self, x) return x * 2 end}) print(t(21))')
add("meta len", 'local t = setmetatable({1,2,3}, {__len=function() return 42 end}) print(#t)')
add("meta eq", 'local a = setmetatable({}, {__eq=function() return true end}) local b = setmetatable({}, {__eq=function() return true end}) print(a == b)')
add("meta concat", 'local t = setmetatable({}, {__concat=function(a,b) return "C" end}) print(t .. "x")')
add("meta tostring num", 'print(tostring(setmetatable({}, {__tostring=function() return 1.5 end})))')
add("rawequal", 'print(rawequal(1, 1.0), rawequal({}, {}))')
add("select var", 'local function f(...) return select("#", ...), select(2, ...) end print(f(1,2,3))')
add("select neg", 'print(select(-1, "a", "b", "c"))')
add("error level", 'local function f() error("x", 2) end print(pcall(f))')
add("pcall nested", 'print(pcall(function() return pcall(error, "inner") end))')
add("getmetatable nil", 'print(getmetatable(5), getmetatable("x"))')
add("setmt readonly", 'print(pcall(setmetatable, {}, {__index=1}))')

add("load env", 'local f = load("return x+y", "c", nil, {x=1, y=2}) print(f())')
add("load chunkname", 'local f = load("error(\"m\")", "mychunk") print(pcall(f))')
add('load syntax', 'print(pcall(load, "if then end"))')
add("dofile missing", 'print(pcall(dofile, "no_such_file.lua"))')
add('require missing', 'print(pcall(require, "no_such_mod"))')

add("utf8 char", 'print(utf8.char(0x1F600), #utf8.char(0x1F600))')
add("utf8 len neg", 'print(pcall(utf8.len, "\xff"))')
add("utf8 offset oob", 'print(pcall(utf8.offset, "abc", 5))')
add("utf8 codepoint range", 'print(pcall(utf8.codepoint, "\\u\{110000}"))')
add("utf8 values", 'print(utf8.codepoint("\\u\{D7FF}\\u\{E000}"))')

add("goto out", 'print(pcall(function() do goto l end ::l:: end))')
add("label scope", 'local function f() ::l:: if true then goto l end end print(pcall(f))')
add("repeat until", 'local i = 0 repeat i = i + 1 until i >= 3 print(i)')
add("numeric for", 'local s = 0 for i = 10, 1, -2 do s = s + i end print(s)')
add("generic for", 'local t = {1,2,3} local s = 0 for k, v in pairs(t) do s = s + v end print(s)')
add("vararg select", 'local function f(...) return (select("#", ...)) end print(f())')
add("local function rec", 'local function f(n) if n == 0 then return 0 end return 1 + f(n - 1) end print(f(100))')
add("upvalue set", 'local x = 0 local function f() x = x + 1 end f() f() print(x)')

# --- multireturn arity for C functions (regression: must be 0, not 1) ---
add("arity lua0", 'local function z() end print(select("#", z()))')
add("arity c0", 'print(select("#", table.insert({}, 1)))')
add("arity c0 wrapped", 'print(select("#", (function() return table.insert({}, 1) end)()))')
add("arity c2", 'print(select("#", string.gsub("a", "a", "b")))')
add("arity c0 stmt", 'local a, b = table.insert({}, 1) print(select("#", a, b))')

add("tostring math", 'print(tostring(1/0), tostring(-1/0), tostring(0/0))')
add("tostring inf", 'print(math.type(1/0), math.type(math.maxinteger))')
add("tonumber bases", 'print(tonumber("0xff"), tonumber("010"), tonumber("1_000"), tonumber("  12  "))')
add("tonumber bad", 'print(tonumber("0x"), tonumber("1.2.3"))')
add("tonumber exp", 'print(tonumber("1e3"), tonumber("0x1p4"))')
add("tostring exp", 'print(tostring(1e16), tostring(1e17))')

fails = 0
lines = []
for name, code in probes:
    rc1, out1, err1 = run(REF, code)
    rc2, out2, err2 = run(WUA, code)
    norm = lambda r: (r[0], r[1].strip())
    if norm((rc1, out1, err1)) != norm((rc2, out2, err2)):
        fails += 1
        lines.append("GAPS %04d  %s\n  ref:   rc=%s out=%r err=%r\n  wua:   rc=%s out=%r err=%r"
                     % (fails, name, rc1, out1.strip(), (err1 or "").strip()[:120],
                        rc2, out2.strip(), (err2 or "").strip()[:120]))

out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build", "gaps.txt")
with open(out, "w", encoding="utf-8") as f:
    f.write("# differential gaps: Wua vs PUC Lua 5.4.8 reference\n")
    f.write("# probes: %d, diverging: %d\n\n" % (len(probes), fails))
    f.write("\n".join(lines) + ("\n" if lines else ""))
print("probes=%d diverging=%d -> %s" % (len(probes), fails, out))
