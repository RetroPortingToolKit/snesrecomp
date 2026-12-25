"""Apply a BPS or IPS patch to a base ROM.

    python3 -I patch.py BASE.sfc PATCH.bps|PATCH.ips OUTPUT.sfc

The result is always an unheadered ROM. Patches made against a ROM with a 512-byte copier header (common for older
IPS patches) are handled: BPS says which source it expects (CRC32); IPS does not, so both layouts are tried and
the one that yields a valid SNES ROM header is kept.
"""
import struct, sys, zlib

HEADER = 512


class PatchError(ValueError):
    pass


def unheadered(rom):
    return rom[HEADER:] if len(rom) % 1024 == HEADER else rom


def crc(b):
    return zlib.crc32(b) & 0xffffffff


# --- BPS -------------------------------------------------------------------------------------------------------------

def apply_bps(src, p):
    if p[:4] != b'BPS1': raise PatchError('not a BPS patch')
    if len(p) < 19 or crc(p[:-4]) != struct.unpack('<I', p[-4:])[0]: raise PatchError('the patch file is damaged')
    i = 4
    def num():
        nonlocal i
        v, s = 0, 1
        while True:
            if i >= len(p) - 12: raise PatchError('the patch file is damaged')
            x = p[i]; i += 1; v += (x & 0x7f) * s
            if x & 0x80: return v
            s <<= 7; v += s
    ss, ts, ms = num(), num(), num(); i += ms
    scrc, tcrc = struct.unpack('<II', p[-12:-4])
    if len(src) != ss or crc(src) != scrc: raise PatchError('wrong source ROM')
    out = bytearray(ts); o = sr = tr = 0
    while i < len(p) - 12:
        d = num(); kind, n = d & 3, (d >> 2) + 1
        if o + n > ts: raise PatchError('the patch file is damaged')
        if kind == 0: out[o:o + n] = src[o:o + n]
        elif kind == 1: out[o:o + n] = p[i:i + n]; i += n
        else:
            d2 = num(); off = (-1 if d2 & 1 else 1) * (d2 >> 1)
            if kind == 2: sr += off; out[o:o + n] = src[sr:sr + n]; sr += n
            else:
                tr += off
                for k in range(n): out[o + k] = out[tr + k]   # may overlap (run-length copies)
                tr += n
        o += n
    if crc(out) != tcrc: raise PatchError('the result does not match the patch')
    return bytes(out)


def bps_source_crc(p):
    return struct.unpack('<I', p[-12:-8])[0]


# --- IPS -------------------------------------------------------------------------------------------------------------

def apply_ips(src, p):
    if p[:5] != b'PATCH': raise PatchError('not an IPS patch')
    out = bytearray(src); i = 5
    while True:
        if i + 3 > len(p): raise PatchError('the patch file is truncated')
        if p[i:i + 3] == b'EOF':
            i += 3
            if len(p) - i == 3: # optional truncation size
                size = int.from_bytes(p[i:i + 3], "big"); del out[size:]; out.extend(bytes(size - len(out)))  # sets the size either way
            elif len(p) != i: raise PatchError('the patch file has trailing data')
            return bytes(out)
        if i + 5 > len(p): raise PatchError('the patch file is truncated')
        off = int.from_bytes(p[i:i + 3], 'big'); n = int.from_bytes(p[i + 3:i + 5], 'big'); i += 5
        if n:
            data = p[i:i + n]; i += n
            if len(data) != n: raise PatchError('the patch file is truncated')
        else:                   # RLE record
            if i + 3 > len(p): raise PatchError('the patch file is truncated')
            n = int.from_bytes(p[i:i + 2], 'big'); data = p[i + 2:i + 3] * n; i += 3
        if off + n > len(out): out.extend(bytes(off + n - len(out)))
        out[off:off + n] = data


def checksum_matches(rom):
    """The SNES internal checksum (sum of all bytes, the part above the largest power of two mirrored) is right."""
    size = 1 << (len(rom).bit_length() - 1)
    total = sum(rom[:size])
    rest = rom[size:]
    if rest: total += sum(rest) * (size // len(rest))
    for base in (0x7FC0, 0xFFC0, 0x40FFC0):
        if base + 0x20 <= len(rom) and int.from_bytes(rom[base + 0x1E:base + 0x20], 'little') == total & 0xFFFF:
            return True
    return False


def pad_to_bank(rom):
    """IPS cannot express trailing zero bytes, so an expanded ROM ending in zeros comes out short (unless the patch
    has a size trailer). Pad to a whole 32 KB bank, or further up to the size the header declares if that is what
    makes the internal checksum add up."""
    if len(rom) % 0x8000 == 0: return rom
    first = bytes(rom) + bytes(-len(rom) % 0x8000)
    declared = max((1024 << rom[b + 0x17] for b in (0x7FC0, 0xFFC0) if b + 0x18 <= len(rom) and rom[b + 0x17] < 14),
                   default=len(first))
    size = len(first)
    while size <= declared:
        cand = bytes(rom) + bytes(size - len(rom))
        if checksum_matches(cand): return cand
        size += 0x8000
    return first


def snes_header_ok(rom):
    """A plausible LoROM/HiROM internal header with a matching checksum complement."""
    for base in (0x7FC0, 0xFFC0, 0x40FFC0):
        if base + 0x20 > len(rom): continue
        h = rom[base:base + 0x20]
        csum, comp = int.from_bytes(h[0x1E:0x20], 'little'), int.from_bytes(h[0x1C:0x1E], 'little')
        title_ok = all(0x20 <= c < 0x7F for c in h[:21])
        if title_ok and csum ^ comp == 0xFFFF and h[0x15] & 0xE0 == 0x20: return True
    return False


# --- entry point -----------------------------------------------------------------------------------------------------

def apply(vanilla, patch):
    """Returns (unheadered patched ROM, 'headered' | 'unheadered' = the layout the patch was made against)."""
    clean = unheadered(vanilla)
    layouts = (('unheadered', clean), ('headered', bytes(HEADER) + clean))
    if patch[:4] == b'BPS1':
        want = bps_source_crc(patch)
        for name, src in layouts:
            if crc(src) == want: return unheadered(apply_bps(src, patch)), name
        if len(patch) >= 12:
            # a headered source with a non-zero copier header: try the player's own header if they have one
            if len(vanilla) % 1024 == HEADER and crc(vanilla) == want:
                return unheadered(apply_bps(vanilla, patch)), 'headered'
        raise PatchError(f'this patch is for a different ROM (it expects CRC32 {want:08X}; '
                         f'your ROM is {crc(clean):08X} without a header)')
    if patch[:5] == b'PATCH':
        results = []
        for name, src in layouts:
            try: rom = apply_ips(src, patch)
            except PatchError: continue
            rom = unheadered(rom) if name == 'headered' else rom
            if snes_header_ok(rom): results.append((pad_to_bank(rom), name))
        if not results: raise PatchError('the patch does not produce a valid SNES ROM from this ROM')
        if len(results) == 2 and results[0][0] != results[1][0]:
            # both look valid: prefer the one whose internal checksum adds up (most ROM tools fix it)
            good = [r for r in results if checksum_matches(r[0])]
            if len(good) == 1: return good[0]
            # else: a headered patch writes nothing inside the copier header, an unheadered one usually does
            return results[1] if int.from_bytes(patch[5:8], 'big') >= HEADER else results[0]
        return results[0]
    raise PatchError('not a BPS or IPS patch')


if __name__ == '__main__':
    if len(sys.argv) != 4: sys.exit(__doc__)
    try:
        rom, layout = apply(open(sys.argv[1], 'rb').read(), open(sys.argv[2], 'rb').read())
    except PatchError as e:
        sys.exit(f'{sys.argv[2]}: {e}')
    open(sys.argv[3], 'wb').write(rom)
    print(f'{sys.argv[3]}: {len(rom) // 1024} KB, CRC32 {crc(rom):08X} (patch made for a {layout} ROM)')
