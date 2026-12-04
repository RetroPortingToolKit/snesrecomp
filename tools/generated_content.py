"""Run a declared content transform and stage only its hashed outputs.

This is distinct from a build-tree payload: the source recipe, tracked inputs,
original image, source-built helpers and optional hash-pinned owner inputs all
participate in its identity. An unrelated file in the build cannot enter it.
"""
from __future__ import annotations
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import sys
import tempfile


def digest(path):
    with path.open('rb') as source:
        return hashlib.file_digest(source, 'sha256').hexdigest()


def relative(value):
    path=PurePosixPath(value)
    if not path.parts or path.is_absolute() or '..' in path.parts or '\\' in value or ':' in value:
        raise ValueError(f'Unsafe content path: {value}')
    return path


def files(root):
    result={}
    for directory, dirs, names in os.walk(root, followlinks=False):
        for name in dirs+names:
            path=Path(directory)/name
            if path.is_symlink() or getattr(path, 'is_junction', lambda: False)():
                raise ValueError(f'Content must not follow links: {path}')
        for name in names:
            path=Path(directory)/name
            result[path.relative_to(root).as_posix()]=digest(path)
    return result


def prepare(title, build_dir, rom, metadata, *, variant=None, inputs=(), python=None):
    declaration=metadata.get('generated_content')
    if not declaration:
        if inputs or variant:
            raise ValueError('This title declares no generated content')
        return None
    variant=variant or declaration['build_default']
    if variant not in declaration['variants']:
        raise ValueError(f'Unknown content variant: {variant}')
    provided={}
    for item in inputs:
        key,sep,value=item.partition('=')
        if not sep or key in provided:
            raise ValueError('Use one --content-input ID=PATH per declared input')
        provided[key]=Path(value).resolve()
    allowed={item['id']:item for item in declaration.get('external_inputs', [])}
    if provided.keys()-allowed.keys():
        raise ValueError('Undeclared external content input')
    identity={'declaration':declaration,'variant':variant,'rom':digest(rom),
              'sources':{},'helpers':{},'inputs':{}}
    tracked=subprocess.check_output(['git','ls-files','-z','--',*declaration['inputs']],cwd=title)
    sources=[os.fsdecode(name) for name in tracked.split(b'\0') if name]
    entry=relative(declaration['entry']).as_posix()
    if entry not in sources:
        raise ValueError('Content entry must be a declared tracked input')
    for name in sources:
        path=title/name
        if path.is_symlink() or not path.resolve().is_relative_to(title):
            raise ValueError('Content source leaves the title')
        identity['sources'][name]=digest(path)
    for name in metadata.get('native_helpers', []):
        leaf=name+('.exe' if os.name=='nt' else '')
        identity['helpers'][leaf]=digest(build_dir/leaf)
    for key,item in allowed.items():
        path=provided.get(key)
        needed=variant in item.get('variants', [])
        if not path:
            if needed:
                raise ValueError(f'Missing --content-input {key}=PATH ({item["description"]})')
            continue
        value=digest(path)
        if value!=item['sha256']:
            raise ValueError(f'Unexpected content input: {key}')
        identity['inputs'][key]=value
    key=hashlib.sha256(json.dumps(identity,sort_keys=True).encode()).hexdigest()
    root=build_dir/'generated-content'/key
    receipt=root/'receipt.json'
    output=root/'payload'
    if receipt.is_file():
        record=json.loads(receipt.read_text(encoding='utf-8'))
        if record['identity']==identity and record['files']==files(output):
            return root
        raise ValueError('Generated content differs from its receipt; preserve it for diagnosis')
    root.parent.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='content-',dir=root.parent) as temp:
        work=Path(temp); target=work/'payload';target.mkdir()
        if python is None:
            record=build_dir/'build-python.json'
            python=json.loads(record.read_text(encoding='utf-8'))['executable'] if record.is_file() else sys.executable
        argv=[str(python),'-B',str(title/entry),'--rom',str(rom),
              '--out-dir',str(target),'--helpers-dir',str(build_dir),'--variant',variant]
        for name,path in provided.items():
            argv+=['--input',name+'='+str(path)]
        subprocess.run(argv,cwd=title,check=True)
        actual=files(target)
        if not actual:
            raise ValueError('Content transform produced no files')
        destinations=[relative(value).as_posix() for value in declaration['outputs']]
        for name in actual:
            if not any(name==dest or name.startswith(dest+'/') for dest in destinations):
                raise ValueError(f'Content transform produced undeclared output: {name}')
        (work/'receipt.json').write_text(json.dumps({'identity':identity,'files':actual},sort_keys=True,indent=2)+'\n',encoding='utf-8')
        work.rename(root)
    return root


def stage(root, destination):
    if root is None:
        return set()
    record=json.loads((root/'receipt.json').read_text(encoding='utf-8'))
    source=root/'payload'
    if record['files']!=files(source):
        raise ValueError('Generated content changed after preparation')
    for name in record['files']:
        target=destination.joinpath(*relative(name).parts)
        if target.exists():
            raise ValueError(f'Generated content collides with a package file: {name}')
        target.parent.mkdir(parents=True,exist_ok=True)
        shutil.copy2(source/name,target)
    return set(record['files'])
