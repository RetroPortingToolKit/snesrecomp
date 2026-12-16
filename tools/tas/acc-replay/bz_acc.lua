-- Accurate-SA1 short replay probe (BizHawk side). Env: OUT (dir), GAMEFRAMES (comma list, ascending; last = stop).
-- Writes trace.txt ("frame 0 0 0 lag"), rng.txt ("A clock gameframe"), wram/sram/iram_N.bin at game frames.
local out = os.getenv("OUT"); os.execute('mkdir -p "' .. out .. '"')
local want, last = {}, 0
for n in string.gmatch(os.getenv("GAMEFRAMES"), "%d+") do want[tonumber(n)] = true; last = math.max(last, tonumber(n)) end
while emu.getsystemid() == "NULL" do emu.yield() end
local function dump(domain, size, path)
  local f = io.open(path, "wb")
  for base = 0, size - 1, 4096 do
    local b = memory.read_bytes_as_array(base, math.min(4096, size - base), domain)
    local p = {}; for i = 1, #b do p[i] = string.char(b[i]) end
    f:write(table.concat(p))
  end
  f:close()
end
dump("WRAM", 0x20000, out .. "/wram_poweron.bin")
dump("SA1 BWRAM", memory.getmemorydomainsize("SA1 BWRAM"), out .. "/sram_poweron.bin")
dump("SA1 IRAM", 0x800, out .. "/iram_poweron.bin")
local tr = io.open(out .. "/trace.txt", "w")
local rng = io.open(out .. "/rng.txt", "w")
local game = 0
client.speedmode(6400); client.invisibleemulation(true)
event.onmemoryexecute(function()
  rng:write(string.format("%04X %d %d\n", emu.getregisters()["A"], emu.totalexecutedcycles(), game + 1))
end, 0xRNGPC, "rng", "System Bus")
while true do
  emu.frameadvance()
  local lag = emu.islagged()
  tr:write(string.format("%d 0 0 0 %d %d\n", emu.framecount(), lag and 1 or 0, emu.totalexecutedcycles()))
  if not lag then
    game = game + 1
    if want[game] then
      dump("WRAM", 0x20000, string.format("%s/wram_%06d.bin", out, game))
      dump("SA1 BWRAM", memory.getmemorydomainsize("SA1 BWRAM"), string.format("%s/sram_%06d.bin", out, game))
      dump("SA1 IRAM", 0x800, string.format("%s/iram_%06d.bin", out, game))
    end
  end
  if game >= last then break end
end
tr:close(); rng:close(); client.exit()
