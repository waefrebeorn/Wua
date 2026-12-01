local s = 0
for i = 1, 20000000 do s = s + i end
local t, k = 0, "xxxx"
for i = 1, 2000000 do t = t + #k end
print(s, t)
