local function hook(e) local ar=debug.getinfo(2,"ru")
  local t={} for i=ar.ftransfer, ar.ftransfer+ar.ntransfer-1 do local _,v=debug.getlocal(2,i); t[#t+1]=tostring(v) end
  io.stderr:write(string.format("HOOK %s ftr=%d ntr=%d vals={%s}\n", e, ar.ftransfer, ar.ntransfer, table.concat(t,","))) end
debug.sethook(hook,"cr")
local function fm(a,b) return a,b end
local r1,r2 = fm(7,8)
io.stderr:write("RESULT fm=",r1,r2,"\n")
debug.sethook()
