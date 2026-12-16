-- Play the loaded movie at full speed; log per-frame game state and dump WRAM + save RAM at every level/room load.
-- Output goes to OUT_DIR (env TAS_OUT, default ./tas-dumps): trace.txt ("frame mode lvl anim lagged") and
-- wram_FFFFFF.bin / sram_FFFFFF.bin taken at the end of the first frame of game mode $11 (loading, screen black).
-- The game-specific bytes are env variables: TAS_MODE_ADDR / TAS_LEVEL_ADDR / TAS_ANIM_ADDR (hex WRAM offsets; unset or
-- "none" gives a column of 0s; the trace's lag column is what tas_to_script.py needs) and TAS_LOAD_MODE (hex value of the
-- mode byte that triggers the dumps; unset or "none" for no dumps).
local out = os.getenv("TAS_OUT") or "tas-dumps"
os.execute('mkdir -p "' .. out .. '"')
local trace = io.open(out .. "/trace.txt", "w")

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

-- a low-RAM byte ($0000-$1FFF): in WRAM, or on an SA-1 cart where the game keeps it in I-RAM (direct page, below $100) / BW-RAM (the rest), the usual layout of a game using the SA-1 as its main CPU (see game_byte)
local function addr_env(name, default)
  local v = os.getenv(name) or default
  if v == "none" then return nil end
  return tonumber(v, 16)
end
local MODE_A, LEVEL_A, ANIM_A = addr_env("TAS_MODE_ADDR", "none"), addr_env("TAS_LEVEL_ADDR", "none"), addr_env("TAS_ANIM_ADDR", "none")
local LOAD_MODE = addr_env("TAS_LOAD_MODE", "none")
local function game_byte(a)
  if a == nil then return 0 end
  if not SA1 then return memory.read_u8(WRAM_BASE + a, WRAM) end
  if a < 0x100 then return memory.read_u8(a, "SA1 IRAM") end
  return memory.read_u8(a, "SA1 BWRAM")
end

local function dump(domain, size, path, offset)
  offset = offset or 0
  local f = io.open(path, "wb")
  local chunk = 4096
  for base = 0, size - 1, chunk do
    local bytes = memory.read_bytes_as_array(offset + base, math.min(chunk, size - base), domain)
    local parts = {}
    for i = 1, #bytes do parts[i] = string.char(bytes[i]) end
    f:write(table.concat(parts))
  end
  f:close()
end

client.speedmode(6400)
client.invisibleemulation(true)
local prev_mode = -1
while true do
  emu.frameadvance()
  local fc = emu.framecount()
  local mode = game_byte(MODE_A)
  trace:write(string.format("%d %02x %02x %02x %d\n", fc, mode, game_byte(LEVEL_A), game_byte(ANIM_A), emu.islagged() and 1 or 0))
  if LOAD_MODE and mode == LOAD_MODE and prev_mode ~= LOAD_MODE then
    dump(WRAM, 0x20000, string.format("%s/wram_%06d.bin", out, fc), WRAM_BASE)
    dump(CART, memory.getmemorydomainsize(CART), string.format("%s/sram_%06d.bin", out, fc))
    if SA1 then dump("SA1 IRAM", 0x800, string.format("%s/iram_%06d.bin", out, fc)) end
  end
  prev_mode = mode
  if movie.mode() == "FINISHED" or movie.mode() == "INACTIVE" then break end
end
trace:close()
client.exit()
