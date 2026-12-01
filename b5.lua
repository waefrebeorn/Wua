local t = {}
for i = 1, 3 do local x = i; t[i] = function() return x, i end end
print(t[1](), t[2](), t[3]())
local u = {}
for i = 1, 3 do u[i] = function() return i end end
print(u[1](), u[2](), u[3]())
