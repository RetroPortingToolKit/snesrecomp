-- Stop the loaded movie just before a window of frames and let the trace logger record it (the trace logger can only
-- be started by hand: Lua can open its window but not start logging).
-- Env: TAS_TRACE_FROM (first BizHawk frame to trace), TAS_TRACE_FRAMES (how many, default 3), TAS_STATE_DIR (cache
-- of savestates at the pause frame; the movie must stay the same for a cached state to be valid).
-- 1. Runs at full speed to the end of frame TAS_TRACE_FROM - 1, pauses, opens Tools > Trace Logger.
-- 2. In the Trace Logger: tick "To File", choose the file, click Start. Then unpause the emulator (Pause key or
--    Emulation > Pause).
-- 3. The script runs TAS_TRACE_FRAMES frames and pauses again: click Stop in the Trace Logger, close BizHawk.
-- The bsnes core's trace lines carry the beam position (V: scanline, H: dot clock) of every instruction.
while emu.getsystemid() == "NULL" do emu.yield() end
local from = tonumber(os.getenv("TAS_TRACE_FROM") or "0")
local frames = tonumber(os.getenv("TAS_TRACE_FRAMES") or "3")
if from < 1 then error("set TAS_TRACE_FROM") end

-- The fast-forward is the slow part: no rendering, no throttle, and a savestate cached at the pause frame
-- (TAS_STATE_DIR, default the directory of this script's run) so a later trace in the same place starts there.
local state_dir = os.getenv("TAS_STATE_DIR")
local cached = state_dir and string.format("%s/frame_%d.State", state_dir, from - 1)
-- the state at the pause frame, else the nearest checkpoint before it (bizhawk_checkpoint_states.lua)
local step = tonumber(os.getenv("TAS_STATE_STEP") or "10000")
local checkpoint = state_dir and string.format("%s/frame_%d.State", state_dir, math.floor(from / step) * step - 1)
for _, path in ipairs({cached, checkpoint}) do
  local f = path and io.open(path, "rb")
  if f then
    f:close()
    savestate.load(path)
    break
  end
end
if emu.framecount() < from - 1 then
  console.log(string.format("Fast-forwarding to frame %d ...", from - 1))
  client.speedmode(6400)
  client.frameskip(9)
  client.invisibleemulation(true)
  while emu.framecount() < from - 1 do emu.frameadvance() end
  client.invisibleemulation(false)
  client.frameskip(0)
  if cached then
    savestate.save(cached)
    -- Opening the Trace Logger straight after an invisible fast-forward crashes BizHawk; starting from a loaded
    -- state (as a launch with the cached state does) does not.
    savestate.load(cached)
  end
end
client.speedmode(100)
client.pause()
client.opentracelogger()
gui.addmessage(string.format("Paused at frame %d. Trace Logger: To File, Start; then unpause.", emu.framecount()))
console.log(string.format("Paused at frame %d. In the Trace Logger: tick To File, Start; then unpause.", emu.framecount()))
while client.ispaused() do
  gui.text(10, 10, string.format("PAUSED at frame %d: Trace Logger To File, Start, then unpause.", emu.framecount()), "lime")
  emu.yield()
end
for i = 1, frames do emu.frameadvance() end
client.pause()
gui.addmessage(string.format("Traced frames %d-%d. Click Stop in the Trace Logger.", from, from + frames - 1))
console.log(string.format("Traced frames %d-%d. Click Stop in the Trace Logger, then close BizHawk.", from, from + frames - 1))
