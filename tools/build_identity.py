"""Bind a reusable compiled candidate to the sources and configuration it used."""
import hashlib
import json
from pathlib import Path
import subprocess


def sha(path):
    with path.open('rb') as stream:return hashlib.file_digest(stream,'sha256').hexdigest()


def sources(title,engine,ui):
    result={}
    for name,path in [('title',title),('engine',engine),('ui',ui)]:
        def git(*args):
            return subprocess.check_output(['git','-C',str(path),*args])
        result[name]={'commit':git('rev-parse','HEAD').decode().strip(),
            'changes':hashlib.sha256(git('diff','--binary','HEAD')+
                git('status','--porcelain','--ignore-submodules=none')).hexdigest()}
    return result


def save(build_dir,source_identity,executable):
    record={'sources':source_identity,'executable':executable.name,'executable_sha256':sha(executable),
            'configuration_sha256':sha(build_dir/'CMakeCache.txt')}
    (build_dir/'compiled-source.json').write_text(json.dumps(record,sort_keys=True,indent=2)+'\n',encoding='utf-8')


def verify(build_dir,source_identity,executable):
    record=json.loads((build_dir/'compiled-source.json').read_text(encoding='utf-8'))
    if record!={'sources':source_identity,'executable':executable.name,'executable_sha256':sha(executable),
                'configuration_sha256':sha(build_dir/'CMakeCache.txt')}:
        raise ValueError('Compiled candidate does not match the current title/engine/UI sources or configuration')
