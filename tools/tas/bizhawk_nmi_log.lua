-- Play the loaded movie at full speed and log every NMI entry: "N g<game frame being played> <cycles> pc=<resume PC>".
-- Game frame numbering as in bizhawk_dump_game_frames.lua (the Nth non-lag frame; an NMI in a lag frame carries the number
-- of the next game frame, as the runner's SNESRECOMP_NMI_LOG does). <cycles> = emu.totalexecutedcycles() at the first
-- instruction of the NMI handler (the exec hook on the NMI vector): our "m=" is the same moment on another origin, so
-- nmicheck.py compares clock differences. Env: W_OUT (output file), W_TO (stop after this many game frames).
while emu.getsystemid() == "NULL" do emu.yield() end
local out = io.open(os.getenv("W_OUT"), "w")
local game = 0
local to = tonumber(os.getenv("W_TO"))
local vec = memory.read_u16_le(0xFFEA, "System Bus")
out:write(string.format("vec %04X\n", vec))
for _, addr in ipairs({vec, 0x800000 + vec}) do
  event.onmemoryexecute(function()
    local r = emu.getregisters()
    out:write(string.format("N g%d %d pc=%04X\n", game + 1, emu.totalexecutedcycles(),
                            memory.read_u16_le(r["S"] + 2, "System Bus")))
  end, addr, "nmi" .. addr, "System Bus")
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
