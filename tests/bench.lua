-- tests/bench.lua -- the numbers docs/perf-research.md quotes.
-- Run on both engines:  wua bench.lua   |   lua54ref.exe bench.lua
-- Self-timed with os.clock so process startup is not in the number.
local function bench(name, n, fn)
  local t0 = os.clock()
  local r = fn(n)
  local dt = os.clock() - t0
  print(string.format("%-10s n=%-9d %.3fs  %s", name, n, dt, tostring(r)))
  return dt
end

bench("loop", 2000000, function(n)
  local s = 0
  for i = 1, n do s = s + i end
  return s
end)

bench("call", 1000000, function(n)
  local function f(x) return x + 1 end
  local s = 0
  for i = 1, n do s = f(s) end
  return s
end)

bench("upvalue", 1000000, function(n)
  local x = 0
  local function inc() x = x + 1 end
  for i = 1, n do inc() end
  return x
end)

bench("table", 200000, function(n)
  local t = {}
  for i = 1, n do t[i] = i end
  local s = 0
  for i = 1, n do s = s + t[i] end
  return s
end)

bench("method", 300000, function(n)
  local o = {}
  function o:m(x) return x + 1 end
  local s = 0
  for i = 1, n do s = o:m(s) end
  return s
end)

bench("closure", 100000, function(n)
  local fs = {}
  for i = 1, n do fs[i] = function() return i end end
  local s = 0
  for i = 1, n do s = s + fs[i]() end
  return s
end)

bench("string", 20000, function(n)
  local s = ""
  for i = 1, n do s = s .. "x" end
  return #s
end)

bench("sort", 20000, function(n)
  local t = {}
  for i = 1, n do t[i] = (i * 7919) % n end
  table.sort(t)
  return t[1]
end)

-- Global and field access: what inline caches are for (docs/lilypads.md P5).
bench("global", 500000, function(n)
  local s = 0
  for i = 1, n do s = s + math.floor(1.5) end
  return s
end)

bench("field", 500000, function(n)
  local o = {a = 1}
  local s = 0
  for i = 1, n do s = s + math.floor(o.a) + math.abs(o.a) end
  return s
end)
