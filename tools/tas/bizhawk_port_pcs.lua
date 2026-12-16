-- Log every execution of the given PCs (the instructions that access the sound CPU ports $2140-$2143) with the master clock:
-- "g<game frame> <pc> <emu.totalexecutedcycles()> a=<A>". BizHawk's bsnes core does not call memory hooks for $2140-3 after boot, but
-- execute hooks work. The clock is the one at the start of the instruction (compare ours by the instruction's access cycle).
-- Env: W_OUT (file), W_TO (stop after this many game frames), W_FROM (first game frame to log, default 0),
-- W_PCS (comma-separated hex PCs, bank included; each is also hooked in its mirror bank $00<->$80).
while emu.getsystemid() == "NULL" do emu.yield() end
local out = io.open(os.getenv("W_OUT"), "w")
local to = tonumber(os.getenv("W_TO"))
local from = tonumber(os.getenv("W_FROM") or "0")
local game = 0
for s in string.gmatch(os.getenv("W_PCS"), "[^,]+") do
  local pc = tonumber(s, 16)
  for _, addr in ipairs({pc, pc ~ 0x800000}) do
    event.onmemoryexecute(function()
      if game + 1 < from then return end
      local r = emu.getregisters()
      out:write(string.format("g%d %06X %d a=%04X\n", game + 1, pc, emu.totalexecutedcycles(), r["A"]))
    end, addr, string.format("p%06X", addr), "System Bus")
  end
end
client.speedmode(6400)
client.invisibleemulation(true)
while game < to do
  emu.frameadvance()
  if not emu.islagged() then game = game + 1 end
end
out:write("end\n")
out:close()
client.exit()
