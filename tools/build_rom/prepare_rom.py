"""Write the unheadered image of a ROM and say which cartridge mapping the compile-list tools read it as.

    python3 -I prepare_rom.py ROM OUTPUT.sfc

Drops a 512-byte copier header (a size of 512 modulo 1024) and refuses an image smaller than one 32 KB bank. A
mapping the tools do not handle (ExLoROM) is reported, not refused: the project is still scaffolded and built, with
nothing compiled (tools/compile_list/rommap.py). Exit status: 0 written, 1 refused.
"""
import os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.append(HERE)  # after the stdlib: -I leaves the script directory off sys.path
sys.path.append(os.path.join(HERE, '..', 'compile_list'))
from patch import unheadered  # noqa: E402
from rommap import RomMap  # noqa: E402


def main():
    if len(sys.argv) != 3:
        print(__doc__); return 2
    rom = unheadered(open(sys.argv[1], 'rb').read())
    if len(rom) < 0x8000:
        print(f'prepare_rom.py: {sys.argv[1]}: {len(rom)} bytes is smaller than one 32 KB bank', file=sys.stderr)
        return 1
    try:
        print(f'mapping: {RomMap(rom).kind}, {len(rom) // 1024} KB')
    except ValueError as e:
        print(f'prepare_rom.py: {e}: nothing will be compiled from the static tools')
    open(sys.argv[2], 'wb').write(rom)
    return 0


if __name__ == '__main__':
    sys.exit(main())
