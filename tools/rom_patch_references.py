"""Encode IPS results as BPS source references, without copying retail runs.

The original image stays read-only. Only community literals and offsets into
the player's original image are stored in the resulting patch.
"""
import argparse
from pathlib import Path
import struct
import zlib
from image_overlay import apply_ips


def number(value):
    encoded = bytearray()
    while True:
        byte = value & 127
        value >>= 7
        if not value:
            encoded.append(byte | 128)
            return encoded
        encoded.append(byte)
        value -= 1


def encode(source, target):
    # Any retail run of 16 bytes or more becomes a source reference. This
    # includes relocated graphics; merely omitting unchanged IPS writes would
    # leave those bytes in the release.
    width = 16
    index = {}
    for offset in range(max(0, len(source) - width + 1)):
        index.setdefault(source[offset:offset + width], offset)
    patch = bytearray(b'BPS1')
    patch += number(len(source)) + number(len(target)) + number(0)
    cursor = relative = 0
    literals = bytearray()

    def flush():
        if literals:
            patch.extend(number(((len(literals) - 1) << 2) | 1))
            patch.extend(literals)
            literals.clear()

    while cursor < len(target):
        offset = index.get(target[cursor:cursor + width])
        if offset is None:
            literals.append(target[cursor])
            cursor += 1
            continue
        flush()
        length = width
        while (offset + length < len(source) and cursor + length < len(target)
               and source[offset + length] == target[cursor + length]):
            length += 1
        if offset == cursor:
            patch.extend(number((length - 1) << 2))
        else:
            patch.extend(number(((length - 1) << 2) | 2))
            delta = offset - relative
            patch.extend(number((abs(delta) << 1) | (delta < 0)))
            relative = offset + length
        cursor += length
    flush()
    patch.extend(struct.pack('<II', zlib.crc32(source), zlib.crc32(target)))
    patch.extend(struct.pack('<I', zlib.crc32(patch)))
    return bytes(patch)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rom', type=Path, required=True)
    parser.add_argument('--ips', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    source = args.rom.read_bytes()
    if len(source) % 0x8000 == 512:
        source = source[512:]
    target = apply_ips(source, args.ips.read_bytes())
    args.out.write_bytes(encode(source, target))


if __name__ == '__main__':
    main()
