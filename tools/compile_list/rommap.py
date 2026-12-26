"""Cartridge address mapping for the tools: LoROM, HiROM, ExHiROM, S-DD1 and SA-1.

Follows the SNESRecomp recompiler's mapping (recompiler/snes65816.py: detect_rom_mapping, rom_offset,
rom_bank_mirror), so the tools and the generator agree on which bytes an address reaches:

- LoROM (map mode $20/$30): banks $00-$7D and their $80-$FF mirrors, $8000-$FFFF in each, 32 KB per bank.
- SA-1 (map mode $23, cartridge type $34/$35), Super MMC at its reset state: banks $00-$3F:$8000-$FFFF are the first
  2 MB LoROM-style, $80-$BF:$8000-$FFFF the next 2 MB, $C0-$FF the whole ROM linearly (64 KB per bank). $80-$BF is
  not a mirror of $00-$3F, and $C0 + n reaches the same bytes as the LoROM-style banks 2n and 2n+1.
- HiROM (map mode $x1) and ExHiROM ($x5, header in the second 4 MB half): banks $40-$7D and $C0-$FF are whole 64 KB
  banks, $00-$3F and $80-$BF show the upper half ($8000-$FFFF) of the same pages (banks $FE/$FF are ROM, $7E/$7F work
  RAM). On ExHiROM address bit 23 selects the 4 MB half (inverted into the offset's bit 22) and $80 is no mirror.
  Detection scores the internal headers the way the recompiler does, so both read a ROM as the same mapping.
- S-DD1 (chip nibble 4 in a LoROM header, or above 4 MB): LoROM windows in $00-$3F/$80-$BF, banks $C0-$FF through the
  chip's MMC at its reset state (1 MB pages 0-3 in $C0-$CF .. $F0-$FF).
  ExLoROM is not handled: RomMap raises ValueError.

identity(pc24) names the ROM location an address reaches (its file offset), for "the same code" comparisons across
aliases; addresses written to symbols.toml stay the address the code was reached through.
"""
LOROM, SA1, HIROM, EXHIROM, SDD1 = 'lorom', 'sa1', 'hirom', 'exhirom', 'sdd1'


def _header_score(rom, base, low_nibble):
    """Conventional header at file offset base: map-mode agreement, a plausible reset vector and a checksum pair."""
    if base < 0 or base + 0x40 > len(rom):
        return -1
    score = 4 if rom[base + 0x15] & 0x0F == low_nibble else 0
    reset = rom[base + 0x3C] | rom[base + 0x3D] << 8
    score += 2 if reset >= 0x8000 and reset != 0xFFFF else 0
    score += 2 if (rom[base + 0x1C] | rom[base + 0x1D] << 8) ^ (rom[base + 0x1E] | rom[base + 0x1F] << 8) == 0xFFFF else 0
    return score


def detect(rom):
    """LOROM, SA1, HIROM, EXHIROM or None (a mapping the tools do not handle)."""
    if len(rom) < 0x8000:
        return None
    if rom[0x7FD5] == 0x23 and rom[0x7FD6] in (0x34, 0x35):
        return SA1
    lo, hi = _header_score(rom, 0x7FC0, 0), _header_score(rom, 0xFFC0, 1)
    if len(rom) >= 0x410000 and rom[0x40FFD5] & 0x0F == 5:
        ex = _header_score(rom, 0x40FFC0, 5)
        if ex > 0 and ex + 4 > max(lo, hi):
            return EXHIROM
    if len(rom) >= 0x408000:
        nib = rom[0x407FD5] & 0x0F
        if (nib == 0 or nib == 2 and rom[0x407FD6] >> 4 != 4) and rom[0x407FFC] | rom[0x407FFD] << 8 >= 0x8000 \
                and not (rom[0x7FD6] >> 4 != 0 and lo > 0) and _header_score(rom, 0x407FC0, nib) + 4 > max(lo, hi):
            return None      # ExLoROM: its own bank-switched map
    if rom[0x7FD6] >> 4 == 4 and lo >= hi and lo > 0 or len(rom) > 0x400000:
        return SDD1
    return HIROM if hi > lo else LOROM


class RomMap:
    def __init__(self, rom):
        self.rom = rom
        self.kind = detect(rom)
        if self.kind is None:
            if len(rom) < 0x8000:
                raise ValueError(f'a {len(rom)}-byte image is smaller than one 32 KB bank')
            raise ValueError(f'map mode ${rom[0x7FD5]:02X} (cartridge type ${rom[0x7FD6]:02X}) is not LoROM, HiROM, ExHiROM, S-DD1 or SA-1')

    def offset(self, pc24):
        """File offset of the ROM byte at pc24, or None if pc24 is not ROM (or past the end of the image)."""
        bank, addr = (pc24 >> 16) & 0xFF, pc24 & 0xFFFF
        if self.kind == SA1:
            if bank >= 0xC0:
                off = ((bank - 0xC0) << 16) | addr
            elif (bank & 0x7F) < 0x40 and addr >= 0x8000:
                off = (0x200000 if bank & 0x80 else 0) | ((bank & 0x3F) << 15) | (addr & 0x7FFF)
            else:
                return None
        elif self.kind == SDD1 and bank >= 0xC0:
            off = ((bank >> 4) & 3) << 20 | ((bank & 0x0F) << 16) | addr
        elif self.kind in (HIROM, EXHIROM):
            if bank in (0x7E, 0x7F) or (bank & 0x7F) < 0x40 and addr < 0x8000:
                return None
            low = (bank & 0x3F) << 16 | addr
            off = low if self.kind == HIROM else (0 if bank & 0x80 else 0x400000) | low
        else:
            bank &= 0x7F
            if addr < 0x8000 or bank >= 0x7E:
                return None
            off = bank * 0x8000 + (addr - 0x8000)
        return off if off < len(self.rom) else None

    def byte(self, pc24):
        off = self.offset(pc24)
        return None if off is None else self.rom[off]

    def canon(self, pc24):
        """The key the tools recognise a routine by: LoROM and HiROM fold the $80-$FF mirror onto $00-$7F (one compile entry
        per routine); ExHiROM and SA-1 have no such mirror, so the address stays as reached."""
        if self.kind == LOROM or self.kind == SDD1 and (pc24 >> 16) < 0xC0 or self.kind == HIROM and (pc24 >> 16) not in (0xFE, 0xFF):
            return pc24 & 0x7FFFFF
        return pc24 & 0xFFFFFF

    def seed_address(self, pc24):
        """The address a routine is written to symbols.toml with. HiROM keeps the bank the code was reached through: the
        analyzer follows its calls from the live bank, so a routine filed under $40-$7D while the game runs it at $C0-$FD
        is generated under both. LoROM files under $00-$7F, as existing projects do."""
        return pc24 & 0xFFFFFF if self.kind == HIROM else self.canon(pc24)

    def identity(self, pc24):
        """The ROM location pc24 reaches (its file offset), or None."""
        return self.offset(pc24)

    def is_ram(self, pc24):
        """Work RAM and, on SA-1, I-RAM and BW-RAM, as the main CPU sees them: code there is built at run time."""
        bank, addr = (pc24 >> 16) & 0xFF, pc24 & 0xFFFF
        if bank in (0x7E, 0x7F):
            return True
        low = (bank & 0x7F) < 0x40
        if low and addr < 0x2000:
            return True
        if self.kind == SA1:
            if low and (0x3000 <= addr < 0x3800 or 0x6000 <= addr < 0x8000):
                return True
            if 0x40 <= bank <= 0x4F:
                return True
        return False
