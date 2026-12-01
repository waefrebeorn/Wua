print(('aaab'):find('a*b$'))
print(('aaab'):find('a+b$'))
local s = string.rep('a', 20000) .. 'b'
print(s:find('a*b$'))
print(#s)
print(s:sub(1,3), s:sub(-1))
