-- Per-operation benchmarks, timed with os.clock inside one process so the ~38 ms
-- process-startup floor on this host does not dominate a measurement.
-- Run: build/wf.exe tests/bench_ops.lua   and   lua54ref.exe tests/bench_ops.lua
local function t(name, n, f)
  local c0 = os.clock()
  f(n)
  print(string.format("%-8s %8d  %.4f s", name, n, os.clock() - c0))
end

t("loop", 2000000, function(n) local s = 0 for i = 1, n do s = s + i end end)
t("call", 1000000, function(n) local function f(x) return x + 1 end local s = 0 for i = 1, n do s = f(i) end end)
t("upvalue", 1000000, function(n) local v = 0 local function inc() v = v + 1 end for i = 1, n do inc() end end)
t("table", 200000, function(n) local tb = {} for i = 1, n do tb[i] = i end local s = 0 for i = 1, n do s = s + tb[i] end end)
t("method", 300000, function(n) local o = {v = 0} function o:m(x) self.v = self.v + x end for i = 1, n do o:m(i) end end)
t("closure", 100000, function(n) local t2 = {} for i = 1, n do t2[i] = function() return i end end end)
t("strcat", 20000, function(n) local s = "" for i = 1, n do s = s .. "x" end end)
t("sort", 20000, function(n) local a = {} for i = 1, n do a[i] = (i * 7919) % n end table.sort(a) end)
t("fmod", 1000000, function(n) local s = 0.0 for i = 1, n do s = s + (i + 0.5) % 1.0 end end)
t("intmod", 1000000, function(n) local s = 0 for i = 1, n do s = s + (i + 3) % 7 end end)
t("assert", 300000, function(n) local c = 0 for i = 1, n do assert(i > 0) c = c + 1 end end)
t("randbit", 530000, function(n) math.randomseed(7) local rb = 53 local s = 0 for i = 0, n - 1 do local x = math.random() if (x * 2^(i % rb)) % 1 >= 0.5 then s = s + 1 end end end)
