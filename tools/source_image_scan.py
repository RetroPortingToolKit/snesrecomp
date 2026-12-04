"""Refuse non-padding runs copied from the original image into release files.

This complements the declared payload manifest; it is not a licence inference.
Every byte offset is checked for 64-byte runs with at least eight distinct
values, excluding generic padding/simple repeating machine-code constants.
ZIP payload members are checked after decompression as well as the ZIP itself.
"""
from pathlib import Path
import io
import zipfile

RUN = 64
CHUNK = 2 * 1024 * 1024


def image_windows(original):
    image = Path(original).read_bytes()
    if len(image) % 0x8000 == 512:
        image = image[512:]
    result = {}
    for offset in range(max(0, len(image) - RUN + 1)):
        window = image[offset:offset + RUN]
        if len(set(window)) >= 8:
            result.setdefault(window, offset)
    return result


def check_stream(stream, label, windows):
    tail = b''
    consumed = 0
    while True:
        block = stream.read(CHUNK)
        if not block:
            return
        data = tail + block
        for offset in range(max(0, len(data) - RUN + 1)):
            source = windows.get(data[offset:offset + RUN])
            if source is not None:
                raise ValueError(f'Original-image bytes in release file {label} '
                                 f'at {consumed - len(tail) + offset:#x} '
                                 f'(image offset {source:#x}, run >= {RUN} bytes)')
        tail = data[-(RUN - 1):]
        consumed += len(block)


def check_file(path, windows):
    with path.open('rb') as stream:
        check_stream(stream, str(path), windows)
    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as archive:
            for item in archive.infolist():
                if item.is_dir():
                    continue
                if item.file_size > 2 * 1024**3:
                    raise ValueError(f'Oversized release ZIP member: {item.filename}')
                with archive.open(item) as stream:
                    check_stream(stream, str(path) + '!' + item.filename, windows)


def assert_no_image_bytes(original, stage):
    windows = image_windows(original)
    if not windows:
        raise ValueError('Original image has no usable scan windows')
    count = 0
    for path in sorted(Path(stage).rglob('*')):
        if path.is_file():
            check_file(path, windows)
            count += 1
    return count
