-- Save a savestate every TAS_STATE_STEP BizHawk frames (default 10000) while the loaded movie plays, with rendering
-- off, into TAS_STATE_DIR as frame_N.State (the pause-frame naming of bizhawk_trace_window.lua: a trace from frame
-- N+1 starts at frame_N.State). Run once per movie; later runs load the nearest state at or before their target.
-- A state is only valid for the same movie and ROM. Writes TAS_STATE_DIR/done when the movie ends.
while emu.getsystemid() == "NULL" do emu.yield() end
local dir = os.getenv("TAS_STATE_DIR") or error("set TAS_STATE_DIR")
local step = tonumber(os.getenv("TAS_STATE_STEP") or "10000")
client.speedmode(6400)
client.frameskip(9)
client.invisibleemulation(true)
while movie.isloaded() and movie.mode() == "PLAY" do
  emu.frameadvance()
  local f = emu.framecount()
  if f % step == step - 1 then savestate.save(string.format("%s/frame_%d.State", dir, f)) end
end
local d = io.open(dir .. "/done", "w"); d:write(tostring(emu.framecount())); d:close()
client.exit()
