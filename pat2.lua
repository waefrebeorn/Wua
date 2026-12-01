local a, b = ('aaab'):find('a*b$'); print('small', a, b)
local s = string.rep('a', 20000) .. 'b'
local c, d = s:find('a*b$'); print('big', c, d)
local e, f = s:find('a+b$'); print('big2', e, f)
local g, h = ('aaab'):find('b'); print('plain', g, h)
