"""Bind a reusable compiled candidate to the sources and configuration it used."""
import hashlib
import json
from pathlib import Path
import subprocess


def sha(path):
    with path.open('rb') as stream:return hashlib.file_digest(stream,'sha256').hexdigest()


PACKAGING_ONLY = frozenset(('tools/package_game.py', 'tools/build_identity.py',
    'tools/release/package_appimage.sh', 'tools/source_image_scan.py'))


def input_tree(root, revision, kind):
    rows = subprocess.check_output(['git','-C',str(root),'ls-tree','-r','-z',revision]).split(b'\0')
    if kind == 'engine':
        rows = [row for row in rows if row and os_path(row) not in PACKAGING_ONLY]
    return hashlib.sha256(b'\0'.join(rows)).hexdigest()


def os_path(row):
    return row.split(b'\t',1)[1].decode('utf-8')


def sources(title,engine,ui):
    result={}
    for name,path in [('title',title),('engine',engine),('ui',ui)]:
        def git(*args):
            return subprocess.check_output(['git','-C',str(path),*args])
        result[name]={'commit':git('rev-parse','HEAD').decode().strip(),
            'tree':git('rev-parse','HEAD^{tree}').decode().strip(),
            'build_input_tree_sha256':input_tree(path,'HEAD',name),
            'changes':hashlib.sha256(git('diff','--binary','HEAD')+
                git('status','--porcelain','--ignore-submodules=none')).hexdigest()}
    return result


def save(build_dir,source_identity,executable):
    record={'sources':source_identity,'executable':executable.name,'executable_sha256':sha(executable),
            'configuration_sha256':sha(build_dir/'CMakeCache.txt')}
    (build_dir/'compiled-source.json').write_text(json.dumps(record,sort_keys=True,indent=2)+'\n',encoding='utf-8')


def verify(build_dir,source_identity,executable):
    record=json.loads((build_dir/'compiled-source.json').read_text(encoding='utf-8'))
    expected={'sources':source_identity,'executable':executable.name,'executable_sha256':sha(executable),
              'configuration_sha256':sha(build_dir/'CMakeCache.txt')}
    if record == expected:
        return record
    if any(record.get(key) != expected[key] for key in expected if key != 'sources'):
        raise ValueError('Compiled candidate executable/configuration differs')
    # Git merge commits may change HEAD while keeping its complete source tree.
    # The engine additionally permits only the named packaging files to change.
    built=record.get('sources',{})
    if set(built) != set(source_identity):
        raise ValueError('Compiled candidate source set differs')
    for name,current in source_identity.items():
        previous=built[name]
        if previous == current:
            continue
        if ('build_input_tree_sha256' not in previous or
            previous.get('changes') != current['changes'] or
            previous['build_input_tree_sha256'] != current['build_input_tree_sha256']):
            raise ValueError('Compiled inputs differ: '+name)
        # The package caller also proves clean source histories and exact pins.
        # Validate the recorded digest against the actual recorded commit below.
    return record


def verify_recorded_inputs(record, title, engine, ui):
    for name,root in (('title',title),('engine',engine),('ui',ui)):
        entry=record['sources'][name]
        if 'build_input_tree_sha256' in entry and input_tree(root,entry['commit'],name) != entry['build_input_tree_sha256']:
            raise ValueError('Recorded compiled tree does not match its commit: '+name)
