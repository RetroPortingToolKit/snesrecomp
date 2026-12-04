"""Extract a pinned tool's runtime without inheriting its update/signature data."""
import argparse
import hashlib
from pathlib import Path
import struct


def extract(source, expected, size, output):
    blob = source.read_bytes()
    if hashlib.sha256(blob).hexdigest() != expected:
        raise ValueError('AppImage tool differs from its pinned hash')
    if not 64 <= size < len(blob) or blob[:6] != b'\x7fELF\x02\x01':
        raise ValueError('Expected the pinned little-endian ELF64 runtime')
    runtime = bytearray(blob[:size])
    table = struct.unpack_from('<Q', runtime, 40)[0]
    stride, count, strings = struct.unpack_from('<HHH', runtime, 58)
    if stride < 64 or strings >= count or table + stride * count > size:
        raise ValueError('Invalid runtime section table')
    rows = [struct.unpack_from('<IIQQQQIIQQ', runtime, table + i * stride) for i in range(count)]
    names_offset, names_size = rows[strings][4:6]
    if names_offset + names_size > size:
        raise ValueError('Invalid runtime section names')
    names = runtime[names_offset:names_offset + names_size]
    for row in rows:
        if row[0] >= len(names):
            raise ValueError('Invalid runtime section name')
        name = names[row[0]:].split(b'\0', 1)[0]
        if name in (b'.upd_info', b'.sha256_sig', b'.sig_key', b'.digest_md5'):
            offset, length = row[4:6]
            if offset + length > size:
                raise ValueError('Invalid runtime metadata section')
            runtime[offset:offset + length] = bytes(length)
    output.write_bytes(runtime)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--sha256', required=True)
    parser.add_argument('--size', type=int, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    extract(args.source, args.sha256, args.size, args.output)
