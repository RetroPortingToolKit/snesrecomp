-- log S-CPU PC + master clock for every instruction in BizHawk frames [FROM, TO]
while emu.getsystemid() == "NULL" do emu.yield() end
local from = tonumber(os.getenv("FROM")); local to = tonumber(os.getenv("TO"))
local f = io.open(os.getenv("OUT"), "w")
local state = os.getenv("STATE")
if state and state ~= "" then local h = io.open(state, "rb"); if h then h:close(); savestate.load(state) end end
client.speedmode(6400); client.invisibleemulation(true)
while emu.framecount() < from - 1 do emu.frameadvance() end
if state and state ~= "" then savestate.save(state) end
local buf = {}
event.onmemoryexecuteany(function(addr)
  buf[#buf + 1] = string.format("%06X %d", addr, emu.totalexecutedcycles())
  if #buf >= 4096 then f:write(table.concat(buf, "\n"), "\n"); buf = {} end
end, "tr", "System Bus")
while emu.framecount() < to do
  emu.frameadvance()
  buf[#buf + 1] = string.format("frame %d %d lag=%s", emu.framecount(), emu.totalexecutedcycles(), tostring(emu.islagged()))
end
f:write(table.concat(buf, "\n"), "\n"); f:close()
client.exit()
