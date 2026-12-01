local t = {f = function(self) return 1, 2, 3 end}
local a, b, c = t:f(); print('luamethod', a, b, c)
local d, e = (t.f)(t); print('dotcall', d, e)
local g, h = string.find('aaab', 'a*b$'); print('dotfind', g, h)
local i, j = ('aaab'):find('b'); print('colonfind', i, j)
