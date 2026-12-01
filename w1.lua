local w1 = (function()
  local x = {[1] = {}}
  setmetatable(x, {__mode = 'v'})
  local i = 0
  while x[1] and i < 500000 do local s = 1 .. 2 .. 3; i = i + 1 end
  return x[1] == nil, i
end)()
print("w1", w1)
