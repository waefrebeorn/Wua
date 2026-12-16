local function hook(e) local ar=debug.getinfo(2,"ru")
  local t={} for i=ar.ftransfer, ar.ftransfer+ar.ntransfer-1 do local _,v=debug.getlocal(2,i); t[#t+1]=tostring(v) end
  io.stderr:write(string.format("HOOK %s ftr=%d ntr=%d vals={%s}\n", e, ar.ftransfer, ar.ntransfer, table.concat(t,","))) end
debug.sethook(hook,"cr")
local function fm(a,b) return a,b end
io.stderr:write("-- plain statement fm(7,8):\n"); fm(7,8)
io.stderr:write("-- assigned local r1,r2=fm(7,8):\n"); local x,y = fm(7,8); io.stderr:write("-- got ",x,y,"\n")
io.stderr:write("-- return fm(7,8) directly:\n"); local z = {fm(7,8)}; io.stderr:write("-- got ",z[1],z[2],"\n")
debug.sethook()
