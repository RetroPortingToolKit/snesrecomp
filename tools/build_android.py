"""Shared Android entry for an existing declared Gradle/NDK title."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import urllib.request
import xml.etree.ElementTree as ET
import zipfile
from build_game import build, ENGINE


def fetch(lock, destination):
    for name,spec in json.loads(lock.read_text(encoding='utf-8')).items():
        if not name.replace('-','').isalnum():raise ValueError('Invalid dependency name')
        target=destination/name;stamp=target/'.verified'
        if stamp.is_file() and stamp.read_text()==spec['sha256']:continue
        archive=destination/(name+'.archive');destination.mkdir(parents=True,exist_ok=True)
        if not archive.exists():
            with urllib.request.urlopen(spec['url']) as src,archive.open('wb') as out:shutil.copyfileobj(src,out)
        with archive.open('rb') as src:
            if hashlib.file_digest(src,'sha256').hexdigest()!=spec['sha256']:raise ValueError('Dependency hash mismatch: '+name)
        if target.exists():raise ValueError('Unverified dependency directory: '+str(target))
        target.mkdir()
        with tarfile.open(archive) as source:
            for entry in source.getmembers():
                parts=Path(entry.name).parts[1:]
                if not parts:continue
                # The retired Ant project contains unused aliases.
                if entry.issym() and '/android-project-ant/' in entry.name:continue
                entry.name='/'.join(parts)
                if not(entry.isfile() or entry.isdir()) or not(target/entry.name).resolve().is_relative_to(target.resolve()):
                    raise ValueError('Unsafe dependency member')
                source.extract(entry,target,filter='data')
        stamp.write_text(spec['sha256'])
        print(name,'verified',flush=True)
    # Existing SDL2 Android-13 receiver compatibility fix. Downloaded sources
    # are isolated in the build cache; no submodule working tree is modified.
    receiver=destination/'SDL/android-project/app/src/main/java/org/libsdl/app/HIDDeviceManager.java'
    if receiver.is_file():
        text=receiver.read_text()
        for name in ('mUsbBroadcast','mBluetoothBroadcast'):
            line=f'        mContext.registerReceiver({name}, filter);'
            replacement=f'''        if (Build.VERSION.SDK_INT >= 33) {{
            mContext.registerReceiver({name}, filter, Context.RECEIVER_NOT_EXPORTED);
        }} else {{
        //noinspection UnspecifiedRegisterReceiverFlag
{line}
        }}'''
            if replacement not in text:
                if text.count(line)!=1:raise ValueError('Review SDL receiver compatibility fix')
                text=text.replace(line,replacement)
        receiver.write_text(text,encoding='utf-8',newline='\n')


def stage_lint_paths(config, dependencies):
    # Older Gradle projects kept locked dependencies in ../external. Preserve
    # their exact per-file lint rules when the engine supplies those sources
    # from its cache instead. Only the build-tree copy is changed.
    if not config.is_file():
        return
    tree=ET.parse(config)
    changed=False
    for rule in tree.iter('ignore'):
        original=rule.get('path','')
        if not original.startswith('../external/'):
            continue
        target=(dependencies/original.removeprefix('../external/')).resolve()
        if not target.is_relative_to(dependencies.resolve()) or not target.is_file():
            continue
        if target.drive==config.drive:
            target=Path(os.path.relpath(target,config.parent))
        rule.set('path',target.as_posix())
        changed=True
    if changed:
        tree.write(config,encoding='utf-8')


def content(archive,output,expected):
    with archive.open('rb') as stream:
        if hashlib.file_digest(stream,'sha256').hexdigest()!=expected:raise ValueError('Desktop content package hash mismatch')
    output.parent.mkdir(parents=True,exist_ok=True)
    with zipfile.ZipFile(archive) as source,zipfile.ZipFile(output,'w',zipfile.ZIP_DEFLATED) as dest:
        for item in source.infolist():
            parts=item.filename.split('/')
            if item.is_dir() or not parts or parts[0] not in ('mods','assets','licenses'):continue
            if '..' in parts or '\\' in item.filename:raise ValueError('Unsafe content member')
            if item.filename.startswith('assets/shaders/') or item.filename.endswith(('.exe','.dll','.cmd','.ps1','.sh','.pcm','.msu')):continue
            dest.writestr(item.filename,source.read(item))


def main():
    p=argparse.ArgumentParser(description=__doc__)
    for name in ('title','rom','build-dir','cache','desktop-package'):
        p.add_argument('--'+name,type=Path,required=True)
    p.add_argument('--desktop-package-sha256',required=True)
    mode=p.add_mutually_exclusive_group()
    mode.add_argument('--signing',type=Path)
    mode.add_argument('--debug',action='store_true')
    mode.add_argument('--qa',action='store_true',help='Optimized release with a separate .qa ID and a local test key')
    p.add_argument('--abis',default='arm64-v8a,x86_64')
    p.add_argument('--cmake',default='cmake',help='CMake 3.24+ executable for Android native dependencies')
    a=p.parse_args();a.title=a.title.resolve();a.build_dir=a.build_dir.resolve();a.cache=a.cache.resolve()
    metadata=json.loads((a.title/'title.json').read_text());android=metadata['android']
    platform = ENGINE/'external/shared-cores/recomp-platform-core'
    if not (platform/'android/java').is_dir() or not (platform/'LICENSE').is_file():
        p.error('Initialize the engine submodules with git submodule update --init --recursive')
    cmake=shutil.which(a.cmake)
    if not cmake:p.error('CMake executable not found: '+a.cmake)
    version=subprocess.check_output([cmake,'--version'],text=True).splitlines()[0].split()[-1]
    if tuple(map(int,version.split('.')[:2])) < (3,24):
        p.error('Android native dependencies require CMake 3.24 or newer')
    build(a.title,a.rom,a.build_dir,a.cache,profile='release',generate_only=True,cmake=cmake)
    dependencies=a.cache/'android-dependencies';fetch(a.title/android['sources'],dependencies)
    source_project=a.title/android['project']
    project=a.build_dir/'android-project'
    # Gradle and generated content belong to the build workspace. Copy only
    # tracked inputs; never inject content.zip into the title checkout.
    tracked=subprocess.check_output(['git','-C',str(a.title),'ls-files','-z','--',android['project']])
    entries=[name for name in tracked.decode('utf-8').split('\0') if name]
    live={Path(name).relative_to(Path(android['project'])).as_posix() for name in entries}
    if project.exists():
        for previous in sorted(project.rglob('*'),reverse=True):
            relative=previous.relative_to(project)
            if any(name in relative.parts for name in ('.gradle','build','.cxx')):continue
            if previous.is_symlink() or getattr(previous,'is_junction',lambda:False)():
                raise ValueError('Copied Android project must not follow links')
            if previous.is_file() and relative.as_posix() not in live:
                # content.zip is replaced just below; retain no stale source.
                previous.unlink()
            elif previous.is_dir() and not any(previous.iterdir()):previous.rmdir()
    for entry in entries:
        if not entry:continue
        source=a.title/entry
        if source.is_symlink():raise ValueError('Android inputs must not follow links')
        target=project/source.relative_to(source_project)
        target.parent.mkdir(parents=True,exist_ok=True)
        shutil.copy2(source,target)
    stage_lint_paths(project/'app/lint.xml',dependencies)
    content(a.desktop_package,project/'app/src/main/assets/content.zip',a.desktop_package_sha256)
    notices = project/'app/src/main/assets/notices'
    notices.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(platform/'LICENSE', notices/'recomp-platform-core.txt')
    env=dict(os.environ,SNESRECOMP_TITLE_ROOT=str(a.title),SNESRECOMP_ROOT=str(ENGINE),SNESRECOMP_GENERATED_DIR=str(a.build_dir/'generated'),
        SNESRECOMP_NATIVE_MODULES_DIR=str(a.build_dir/'native-modules'),SNESRECOMP_ANDROID_DEPENDENCIES=str(dependencies),
        Python3_EXECUTABLE=sys.executable,GRADLE_USER_HOME=str(a.cache/'gradle'),TEMP=str(a.cache/'tmp'),TMP=str(a.cache/'tmp'))
    env['PATH']=str(Path(cmake).resolve().parent)+os.pathsep+env['PATH']
    if a.qa:
        prefix=android['signing_prefix']
        for suffix in ('KEYSTORE','KEY_ALIAS','STORE_PASSWORD','KEY_PASSWORD'):
            env.pop(prefix+'_'+suffix,None)
        env['ANDROID_USER_HOME']=str(a.cache/'qa-android')
    elif not a.debug:
        if not a.signing:p.error('Release APKs require the existing private --signing JSON')
        secrets=json.loads(a.signing.read_text());prefix=android['signing_prefix']
        for suffix,key in [('KEYSTORE','keystore'),('KEY_ALIAS','alias'),('STORE_PASSWORD','store_password'),('KEY_PASSWORD','key_password')]:
            env[prefix+'_'+suffix]=secrets[key]
    wrapper=project/('gradlew.bat' if os.name=='nt' else 'gradlew')
    tasks=['assembleDebug'] if a.debug else ['assembleRelease','lintRelease']
    workers = env.get('CMAKE_BUILD_PARALLEL_LEVEL') or '2'
    subprocess.run([str(wrapper),'-p',str(project),
                    '--init-script',str(ENGINE/'tools/android_platform.init.gradle'),
                    '-PsnesPlatformJava='+str(platform/'android/java'),
                    '-PsnesCmakeVersion='+version,
                    '-PsnesIsolatedQa='+str(a.qa).lower(),
                    *tasks,'-Pabis='+a.abis,'-Pandroid.builder.sdkDownload=false',
                    '--max-workers='+workers,'--console=plain'],cwd=project,env=env,check=True)


if __name__=='__main__':main()
