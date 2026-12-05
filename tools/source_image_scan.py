"""Refuse original-image runs in raw staging and recursively unpacked content.

Check the raw AppDir before compression. ZIP, tar, gzip/bzip2/xz and frozen
PyInstaller payloads are opened recursively. Recognized 7z, RAR, CAB and Zstandard
payloads are refused. LZ4, Brotli, raw zlib and SquashFS receive only the raw-byte
scan; their compressed contents are not checked. Bounds limit expanded data,
members and nesting, never elapsed time.
Padding/simple constants with fewer than eight distinct values and complete
unit/double-step integer ramps (compiler lane offsets) are excluded.
"""
import argparse
import bz2
from contextlib import contextmanager
import gzip
import hashlib
import io
import lzma
from pathlib import Path
import shutil
import tarfile
import tempfile
import zipfile

RUN=64
CHUNK=2*1024*1024
MAX_MEMBER=2*1024**3
MAX_DEPTH=16
MAX_MEMBERS=100000
COOKIE=b'MEI\014\013\012\013\016'
VERIFIED_WINDOWS_LIBRARIES=frozenset()
VERIFIED_PYTHON_LIBRARIES=frozenset()
# Dear ImGui v1.91.9b's complete MIT-licensed embedded ProggyClean font.
# Verify the entire blob before excluding only its byte range; the rest of
# the executable remains scanned. See release/licenses/fonts provenance.
LICENSED_BLOBS=((bytes.fromhex('57bc0000000000000000a0f800040000'),9583,
    '2bb5a3ede77c1188bdc68ca6a7cd12d4fdb32bd7293ef16e2cac288fc3813853'),)

# Exact upstream font, not a filename/type exemption. This unchanged SIL-OFL
# asset contains a coincidental 64-byte run also present in a retail image.
# Provenance: notofonts/symbols NotoSansSymbols2-v2.008 release archive,
# NotoSansSymbols2/{unhinted,hinted}/ttf/NotoSansSymbols2-Regular.ttf.
# https://github.com/notofonts/symbols/releases/tag/NotoSansSymbols2-v2.008
LICENSED_FONTS={
    'c4a0a80f0041ce4be81e2478faad22776d23edb98ae3f0d19bd37044820ecf9d',
}


def image_windows(original):
    data=Path(original).read_bytes()
    if len(data)%0x8000==512:data=data[512:]
    windows={}
    for offset in range(max(0,len(data)-RUN+1)):
        window=data[offset:offset+RUN]
        if len(set(window))>=8:windows.setdefault(window,offset)
    return windows


def licensed_blob_ranges(stream):
    ranges=[];tail=b'';consumed=0
    stream.seek(0)
    while block:=stream.read(CHUNK):
        data=tail+block
        for signature,size,expected in LICENSED_BLOBS:
            offset=data.find(signature)
            while offset>=0:
                start=consumed-len(tail)+offset;resume=stream.tell()
                stream.seek(start);blob=stream.read(size);stream.seek(resume)
                if len(blob)==size and hashlib.sha256(blob).hexdigest()==expected:
                    ranges.append((start,start+size))
                offset=data.find(signature,offset+1)
        tail=data[-max(len(x[0])-1 for x in LICENSED_BLOBS):];consumed+=len(block)
    stream.seek(0)
    return ranges


def arithmetic_constants(window):
    """A complete 64-byte lane-offset ramp is common compiler data."""
    for width in (1,2,4):
        mask=(1<<(8*width))-1
        for order in ('little','big'):
            values=[int.from_bytes(window[i:i+width],order) for i in range(0,len(window),width)]
            step=(values[1]-values[0])&mask
            if step in (1,2,mask,mask-1) and all(((b-a)&mask)==step for a,b in zip(values,values[1:])):
                return True
    return False


def check_stream(stream,label,windows,licensed_ranges=()):
    tail=b'';consumed=0;cookie=False
    while True:
        block=stream.read(CHUNK)
        if not block:return cookie
        data=tail+block
        cookie=cookie or COOKIE in data
        for offset in range(max(0,len(data)-RUN+1)):
            source=windows.get(data[offset:offset+RUN])
            if source is not None:
                position=consumed-len(tail)+offset
                if any(start<=position and position+RUN<=end for start,end in licensed_ranges):
                    continue
                if arithmetic_constants(data[offset:offset+RUN]):
                    continue
                raise ValueError(f'Original-image bytes in release file {label} '
                    f'at {consumed-len(tail)+offset:#x} (image offset {source:#x}, run >= {RUN} bytes)')
        tail=data[-(RUN-1):];consumed+=len(block)


@contextmanager
def expanded(stream,workspace,label):
    with tempfile.SpooledTemporaryFile(max_size=32*1024**2,dir=workspace) as out:
        size=0
        while True:
            block=stream.read(CHUNK)
            if not block:break
            size+=len(block)
            if size>MAX_MEMBER:raise ValueError('Oversized archive member: '+label)
            out.write(block)
        out.seek(0)
        yield out


def _scan(stream,label,windows,workspace,depth=0):
    if depth>MAX_DEPTH:raise ValueError('Archive nesting limit: '+label)
    stream.seek(0)
    font=stream.read(4)==b'\x00\x01\x00\x00'
    stream.seek(0)
    if font and hashlib.file_digest(stream,'sha256').hexdigest() in LICENSED_FONTS:
        print('Verified exact licensed upstream font: '+label)
        return
    stream.seek(0)
    if VERIFIED_PYTHON_LIBRARIES and stream.read(4) in (b'MZ\x90\x00',b'\x7fELF'):
        stream.seek(0)
        if hashlib.file_digest(stream,'sha256').hexdigest() in VERIFIED_PYTHON_LIBRARIES:
            print('Verified exact installed Python runtime library: '+label)
            return
    stream.seek(0)
    if VERIFIED_WINDOWS_LIBRARIES and stream.read(2)==b'MZ':
        stream.seek(0)
        if hashlib.file_digest(stream,'sha256').hexdigest() in VERIFIED_WINDOWS_LIBRARIES:
            print('Verified exact MSYS2 package library: '+label)
            return
    stream.seek(0)
    licensed_ranges=licensed_blob_ranges(stream)
    cookie=check_stream(stream,label,windows,licensed_ranges)
    stream.seek(0);header=stream.read(512);stream.seek(0)
    if header.startswith((b'7z\xbc\xaf\x27\x1c',b'Rar!',b'MSCF',b'\x28\xb5\x2f\xfd')):
        raise ValueError('Unsupported compressed release payload: '+label)
    if zipfile.is_zipfile(stream):
        stream.seek(0)
        with zipfile.ZipFile(stream) as archive:
            if len(archive.infolist())>MAX_MEMBERS:raise ValueError('Too many ZIP entries: '+label)
            for member in archive.infolist():
                if member.is_dir():continue
                if member.file_size>MAX_MEMBER:raise ValueError('Oversized ZIP member: '+label+'!'+member.filename)
                with archive.open(member) as source,expanded(source,workspace,label+'!'+member.filename) as nested:
                    _scan(nested,label+'!'+member.filename,windows,workspace,depth+1)
        return
    stream.seek(0)
    codec=None
    if header.startswith(b'\x1f\x8b'):codec=gzip.GzipFile(fileobj=stream,mode="rb")
    elif header.startswith(b'BZh'):codec=bz2.BZ2File(stream,mode="rb")
    elif header.startswith(b'\xfd7zXZ\x00'):codec=lzma.LZMAFile(stream,mode="rb")
    if codec is not None:
        with codec,expanded(codec,workspace,label+'!decompressed') as nested:
            _scan(nested,label+'!decompressed',windows,workspace,depth+1)
        return
    stream.seek(0)
    try:tar=tarfile.open(fileobj=stream,mode='r:')
    except tarfile.ReadError:tar=None
    if tar is not None:
        with tar as archive:
            for count,member in enumerate(archive):
                if count>=MAX_MEMBERS:raise ValueError('Too many tar entries: '+label)
                if not member.isfile():continue
                if member.size>MAX_MEMBER:raise ValueError('Oversized tar member: '+label+'!'+member.name)
                with archive.extractfile(member) as source,expanded(source,workspace,label+'!'+member.name) as nested:
                    _scan(nested,label+'!'+member.name,windows,workspace,depth+1)
        return
    if header.startswith(b'PYZ\x00') or cookie:
        try:
            from PyInstaller.archive.readers import CArchiveReader
            from PyInstaller.loader.pyimod01_archive import ZlibArchiveReader
        except ImportError as error:
            raise ValueError('Scanning a frozen helper requires its build Python environment: '+label) from error
        # Reader APIs need a filename. The private scan workspace is outside
        # the stage; no archive path is ever used as an extraction pathname.
        with tempfile.NamedTemporaryFile(dir=workspace,delete=False) as saved:
            stream.seek(0);shutil.copyfileobj(stream,saved);path=Path(saved.name)
        try:
            if header.startswith(b'PYZ\x00'):
                archive=ZlibArchiveReader(str(path))
                if len(archive.toc)>MAX_MEMBERS:raise ValueError('Too many frozen modules: '+label)
                for name in archive.toc:
                    data=archive.extract(name,raw=True)
                    if data is None:continue
                    if len(data)>MAX_MEMBER:raise ValueError('Oversized frozen module: '+label+'!'+name)
                    _scan(io.BytesIO(data),label+'!'+name,windows,workspace,depth+1)
            else:
                archive=CArchiveReader(str(path))
                if len(archive.toc)>MAX_MEMBERS:raise ValueError('Too many frozen entries: '+label)
                for name,entry in archive.toc.items():
                    if entry[2]>MAX_MEMBER:raise ValueError('Oversized frozen member: '+label+'!'+name)
                    data=archive.extract(name)
                    _scan(io.BytesIO(data),label+'!'+name,windows,workspace,depth+1)
        finally:
            path.unlink()


def check_file(path,windows,workspace=None):
    path=Path(path)
    if workspace is None:
        with tempfile.TemporaryDirectory(prefix='image-scan-',dir=path.parent) as temporary:
            return check_file(path,windows,temporary)
    with path.open('rb') as stream:_scan(stream,str(path),windows,workspace)


def assert_no_image_bytes(original,stage):
    windows=image_windows(original)
    if not windows:raise ValueError('Original image has no usable scan windows')
    stage=Path(stage);count=0
    with tempfile.TemporaryDirectory(prefix='image-scan-',dir=stage.parent) as workspace:
        for path in sorted(stage.rglob('*')):
            if path.is_symlink() and (not path.exists() or not path.resolve().is_relative_to(stage.resolve())):
                raise ValueError('Release link escapes its staged tree: '+str(path))
            if path.is_file():check_file(path,windows,workspace);count+=1
    return count


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rom',type=Path,required=True)
    parser.add_argument('--stage',type=Path,required=True)
    parser.add_argument('--runtime-dir',type=Path,action='append',default=[])
    parser.add_argument('--python-libraries',action='store_true')
    args=parser.parse_args()
    if args.runtime_dir:
        from release.windows_notices import verified_windows_libraries
        VERIFIED_WINDOWS_LIBRARIES=verified_windows_libraries(args.stage,args.runtime_dir)
    if args.python_libraries:
        from release.windows_notices import verified_python_libraries
        VERIFIED_PYTHON_LIBRARIES=verified_python_libraries()
    print(f'Original-image byte scan: {assert_no_image_bytes(args.rom,args.stage)} staged files checked')
