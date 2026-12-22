-- Play the loaded movie at full speed and dump WRAM + save RAM at the end of chosen game frames.
-- Game frame N = the Nth non-lag frame since power-on (a frame in which the game read its controllers), the same
-- numbering as SNESRECOMP_INPUT_CLOCK=joypad / SNESRECOMP_RAM_SAVE in the recompiled build, so dumps of both sides
-- with the same N show the same moment whatever either side's lag frames.
-- Env: TAS_OUT (output dir), TAS_GAME_FRAMES (comma-separated N, ascending), TAS_STATE (optional: a savestate of
-- the same movie to start from) with TAS_STATE_GAME (the game frames played at that state). Writes wram_N.bin / sram_N.bin (and
-- aram_N.bin, the SPC's 64 KiB, when the core has that domain) and
-- frames.txt ("N bizhawk_frame").
-- TAS_SCRIPT=FILE plays an --input-script file (the recompiled runner's format, '<game frame> BUTTONS' lines, "ports" line
-- ignored; see tas_to_script.py) instead of a movie: no movie is loaded, and before every frame the pad is set to the state
-- of the game frame that frame will be if it is not a lag frame (a lag frame repeats it), the runner's
-- SNESRECOMP_INPUT_CLOCK=joypad rule. Pad 1 only (BizHawk names P1 Up ... P1 R). TAS_PPU=1 also dumps the PPU memories that exist as BizHawk memory domains: vram_N.bin, cgram_N.bin, oam_N.bin (the
-- names the recompiled build's SNESRECOMP_PPU_DUMP=1 writes), and TAS_SHOTS=1 saves client.screenshot as frame_N.png.
-- Screenshots (TAS_SHOTS=1): client.screenshot right after emu.frameadvance is the picture of the frame just emulated on
-- the legacy "BSNES" core (measured on a 2D racing game): 12 consecutive game frames in a race gave 12 different PNGs,
-- identical to the PNGs of an independent run with client.sleep/emu.yield added (so no extra pump is needed), and two runs
-- give byte-identical files. The picture is the 256x224 frame (no overscan, no filter), and 5-bit colour is expanded as
-- round(v*255/31) (the runner's frame_N.png uses v<<3|v>>2: compare with tools/tas/cmp_frames.py, which reduces both
-- to 5 bits). Needs invisible emulation off (set below) or the pictures are black. Bsnes v115 pictures are 512x448 and
-- were seen repeating for several frames (a 2D platformer): if in doubt, check that consecutive shots differ while the game scrolls.
-- With TAS_SHOTS=1 invisible emulation is off (it gives black pictures on the bsnes v115 core). TAS_SCRIPT: see below.
local out = os.getenv("TAS_OUT") or "tas-dumps"
os.execute('mkdir -p "' .. out .. '"')
local want = {}
local last = 0
for n in string.gmatch(os.getenv("TAS_GAME_FRAMES") or "", "%d+") do
  want[tonumber(n)] = true
  if tonumber(n) > last then last = tonumber(n) end
end
local index = io.open(out .. "/frames.txt", "w")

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
-- TAS_CART_SIZE=N: dump only the first N bytes of the cartridge RAM domain (0 = none, so no sram_N.bin). The legacy
-- "BSNES" core reports a 16 MiB CARTRAM for a cart without save RAM (Cx4: Mega Man X2), which takes ~80 s per checkpoint.
local CART_SIZE = tonumber(os.getenv("TAS_CART_SIZE") or "")
-- The SPC's 64 KiB, dumped as aram_*.bin
local APU = has_domain("APURAM") and "APURAM" or (has_domain("SPC RAM") and "SPC RAM" or nil)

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

local PPU = os.getenv("TAS_PPU") == "1"
-- TAS_SCRIPT: the pad state per game frame, as a sorted list of {from game frame, {button = true}}
local script = nil
do
  local path = os.getenv("TAS_SCRIPT")
  if path and path ~= "" then
    local names = {UP = "Up", DOWN = "Down", LEFT = "Left", RIGHT = "Right", SELECT = "Select", START = "Start",
                   Y = "Y", B = "B", X = "X", A = "A", L = "L", R = "R"}
    script = {}
    for line in io.lines(path) do
      local frame, buttons = line:match("^%s*(%d+)%s+(%S+)")
      if frame then
        local pad = {}
        if buttons ~= "-" then
          for b in buttons:gmatch("[^+]+") do pad["P1 " .. (names[b:upper()] or error("unknown button " .. b))] = true end
        end
        script[#script + 1] = {tonumber(frame), pad}
      end
    end
  end
end
local script_at, script_pad = 0, {}
local function script_set(gf)  -- the pad of game frame gf (frames are visited in ascending order)
  while script_at < #script and script[script_at + 1][1] <= gf do
    script_at = script_at + 1
    script_pad = script[script_at][2]
  end
  joypad.set(script_pad)
end
local SHOTS = os.getenv("TAS_SHOTS") == "1"
local PPU_DOMAINS = {{"VRAM", "vram"}, {"CGRAM", "cgram"}, {"OAM", "oam"}}  -- bsnes v115's "OBJECTS" is not the OAM layout: skipped
local game = 0
local state = os.getenv("TAS_STATE")
if state and state ~= "" then
  savestate.load(state)
  game = tonumber(os.getenv("TAS_STATE_GAME") or error("TAS_STATE needs TAS_STATE_GAME"))
end
client.speedmode(6400)
client.frameskip(0)
-- invisible emulation gives black client.screenshot frames on the bsnes v115 core
client.invisibleemulation(not SHOTS)
while true do
  if script then script_set(game + 1) end
  emu.frameadvance()
  if not emu.islagged() then
    game = game + 1
    if want[game] then
      dump(WRAM, 0x20000, string.format("%s/wram_%06d.bin", out, game), WRAM_BASE)
      local cart_size = memory.getmemorydomainsize(CART)
      if CART_SIZE and CART_SIZE < cart_size then cart_size = CART_SIZE end
      if cart_size > 0 then dump(CART, cart_size, string.format("%s/sram_%06d.bin", out, game)) end
      if SA1 then dump("SA1 IRAM", 0x800, string.format("%s/iram_%06d.bin", out, game)) end
      if APU then dump(APU, 0x10000, string.format("%s/aram_%06d.bin", out, game)) end
      if PPU then
        for _, d in ipairs(PPU_DOMAINS) do
          if has_domain(d[1]) then dump(d[1], memory.getmemorydomainsize(d[1]), string.format("%s/%s_%06d.bin", out, d[2], game)) end
        end
      end
      if SHOTS then client.screenshot(string.format("%s/frame_%06d.png", out, game)) end
      index:write(string.format("%d %d\n", game, emu.framecount()))
      index:flush()
    end
  end
  if game >= last or (not script and (movie.mode() == "FINISHED" or movie.mode() == "INACTIVE")) then break end
end
index:close()
client.exit()
