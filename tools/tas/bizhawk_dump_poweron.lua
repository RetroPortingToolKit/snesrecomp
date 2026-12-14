-- Dump the power-on WRAM and save RAM of the loaded movie (before its first frame runs), so the recompiled build can
-- start from the same memory contents: SNESRECOMP_RAM_LOAD=1:wram_poweron.bin:sram_poweron.bin.
-- bsnes fills WRAM with a seed-derived pattern at power-on; games that read memory they never wrote depend on it.
-- Env: TAS_OUT (output dir).
local out = os.getenv("TAS_OUT") or "tas-dumps"
os.execute('mkdir -p "' .. out .. '"')
-- The script can start before BizHawk has loaded the ROM (the core is then NullHawk, without memory domains): wait,
-- without running a frame, until the real core is up.
while emu.getsystemid() == "NULL" do emu.yield() end
-- Cartridge RAM: "CARTRAM", or on SA-1 carts "SA1 BWRAM" (plus the SA-1's 2 KiB "SA1 IRAM", dumped as iram_*.bin)
local function has_domain(name)
  for _, d in ipairs(memory.getmemorydomainlist()) do if d == name then return true end end
  return false
end
-- Work RAM: the "WRAM" domain, or on cores without it (the legacy "BSNES" libsnes core) the system bus at $7E0000
local WRAM, WRAM_BASE = "WRAM", 0
if not has_domain("WRAM") then WRAM, WRAM_BASE = "System Bus", 0x7E0000 end
local SA1 = has_domain("SA1 IRAM")
local CART = SA1 and "SA1 BWRAM" or "CARTRAM"

local function dump(domain, size, path, offset)
  offset = offset or 0
  local f = io.open(path, "wb")
  for base = 0, size - 1, 4096 do
    local bytes = memory.read_bytes_as_array(offset + base, math.min(4096, size - base), domain)
    local parts = {}
    for i = 1, #bytes do parts[i] = string.char(bytes[i]) end
    f:write(table.concat(parts))
  end
  f:close()
end
dump(WRAM, 0x20000, out .. "/wram_poweron.bin", WRAM_BASE)
dump(CART, memory.getmemorydomainsize(CART), out .. "/sram_poweron.bin")
if SA1 then dump("SA1 IRAM", 0x800, out .. "/iram_poweron.bin") end
local f = io.open(out .. "/frame.txt", "w"); f:write(emu.framecount() .. "\n"); f:close()
client.exit()
