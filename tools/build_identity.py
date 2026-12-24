"""Bind a reusable compiled candidate to the sources and configuration it used."""
import hashlib
import json
from pathlib import Path
import subprocess


def sha(path):
    with path.open('rb') as stream:return hashlib.file_digest(stream,'sha256').hexdigest()


PACKAGING_ONLY = frozenset(('tools/package_game.py', 'tools/build_identity.py', 'tools/title_sources.py',
    'tools/release/package_appimage.sh', 'tools/source_image_scan.py'))


def input_tree(root, revision, kind):
    rows = subprocess.check_output(['git','-C',str(root),'ls-tree','-r','-z',revision]).split(b'\0')
    if kind == 'engine':
        rows = [row for row in rows if row and os_path(row) not in PACKAGING_ONLY]
    return hashlib.sha256(b'\0'.join(rows)).hexdigest()


def os_path(row):
    return row.split(b'\t',1)[1].decode('utf-8')


def born(path):
    return subprocess.run(['git','-C',str(path),'rev-parse','--verify','-q','HEAD'],
                          stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL).returncode == 0


def unborn_files(path):
    """A checkout before its first commit, identified by its files: every file
    Git would add, with its SHA-256 (nested checkouts are identified on their
    own, as a base title)."""
    names = subprocess.check_output(['git','-C',str(path),'ls-files','-z','--cached','--others',
                                     '--exclude-standard']).split(b'\0')
    rows = []
    for name in sorted(n for n in names if n):
        file = Path(path) / name.decode('utf-8')
        if file.is_file() and not file.is_symlink():
            rows.append(name + b'\t' + sha(file).encode())
    return hashlib.sha256(b'\0'.join(rows)).hexdigest()


def sources(title,engine,ui,base=None):
    """Identity of every checkout compiled: the title, the engine, the UI and,
    for a derived title (title.json "base_title"), its base title's checkout."""
    result={}
    roots=[('title',title),('engine',engine),('ui',ui)]
    if base is not None:
        roots.append(('base',base))
    for name,path in roots:
        def git(*args):
            return subprocess.check_output(['git','-C',str(path),*args])
        status=git('status','--porcelain','--ignore-submodules=none')
        if not born(path):
            files=unborn_files(path)
            result[name]={'commit':'unborn','tree':'','build_input_tree_sha256':files,
                'changes':hashlib.sha256(files.encode()+status).hexdigest()}
            continue
        result[name]={'commit':git('rev-parse','HEAD').decode().strip(),
            'tree':git('log','-1','--format=%T').decode().strip(),
            'build_input_tree_sha256':input_tree(path,'HEAD',name),
            'changes':hashlib.sha256(git('diff','--binary','HEAD')+status).hexdigest()}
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


def verify_recorded_inputs(record, title, engine, ui, base=None):
    """The recorded input trees are those of the recorded commits, for every
    checkout sources() identified: the base of a derived title included."""
    roots={'title':title,'engine':engine,'ui':ui}
    if base is not None:
        roots['base']=base
    if set(record['sources']) != set(roots):
        raise ValueError('Compiled candidate source set differs: built from '+
                         ', '.join(sorted(record['sources']))+'; packaging '+', '.join(sorted(roots)))
    for name,root in roots.items():
        entry=record['sources'][name]
        if entry.get('commit') == 'unborn':
            raise ValueError(f'The {name} checkout had no commits when this was compiled ({root}); '
                             'its sources cannot be verified. Commit them and build again.')
        if 'build_input_tree_sha256' in entry and input_tree(root,entry['commit'],name) != entry['build_input_tree_sha256']:
            raise ValueError('Recorded compiled tree does not match its commit: '+name)
