-- Time every command the game sends the sound CPU and the moment the driver answers, over a whole movie, unattended.
-- BizHawk's bsnes core does not report port reads past boot, but execute hooks work everywhere and
-- emu.totalexecutedcycles() counts master clocks from power-on (the same clock as the build's M), so the hooks log
-- (frame, master clock) at the given PCs.
-- Env: TAS_OUT (directory), TAS_WAITS_TO (last BizHawk frame), TAS_WAIT_PCS (comma-separated hex PCs, bank
-- included; each is also hooked in its other-half mirror bank, $00<->$80), TAS_STATE (optional: a savestate of the
-- same movie to start from, e.g. a checkpoint from bizhawk_checkpoint_states.lua; the cycle count is in the state).
-- Output: waits.txt "<frame> <pc> <master>" (flushed per line), progress (frame, every 1000), done.
while emu.getsystemid() == "NULL" do emu.yield() end
local out = os.getenv("TAS_OUT") or "."
local to = tonumber(os.getenv("TAS_WAITS_TO") or "1000")
local pcs = os.getenv("TAS_WAIT_PCS") or error("set TAS_WAIT_PCS")
local state = os.getenv("TAS_STATE")
if state and state ~= "" then savestate.load(state) end
local log = assert(io.open(out .. "/waits.txt", "w"))
log:write(string.format("# start %d %d\n", emu.framecount(), emu.totalexecutedcycles()))
for s in string.gmatch(pcs, "[^,]+") do
  local pc = tonumber(s, 16)
  for _, addr in ipairs({pc, pc ~ 0x800000}) do
    event.onmemoryexecute(function()
      log:write(string.format("%d %06X %d\n", emu.framecount(), pc, emu.totalexecutedcycles()))
      log:flush()
    end, addr, string.format("w%06X", addr), "System Bus")
  end
end
client.invisibleemulation(true)
client.frameskip(9)
client.speedmode(6400)
while emu.framecount() < to do
  emu.frameadvance()
  if emu.framecount() % 1000 == 0 then
    local p = io.open(out .. "/progress", "w"); p:write(emu.framecount(), "\n"); p:close()
  end
end
log:close()
local d = io.open(out .. "/done", "w"); d:write("ok\n"); d:close()
client.exit()
