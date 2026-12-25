#!/usr/bin/env python3
"""Build and package an optimized SNES title; never publishes a release."""
from __future__ import annotations

import argparse
import fnmatch
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from build_game import build
from release.runtime_dependencies import bundle_windows_runtime
from content_helpers import built_helpers
import helper_python


FORBIDDEN = ("*.sfc", "*.smc", "*.rom", "*.bin", "*.iso", "*.chd", "*.cue",
             "*.gpr", "*.rep/*", "*/funcs.h", "*/dispatch_v2.c", "*.pdb",
             "rom.cfg", "*.srm", "*.state", "*.sav", "*toolchain*", "*emulator*.exe")


def assert_release_sources(title, build_dir=None):
    """Refuse changed or mismatched sources before and after the build."""
    engine = Path(__file__).resolve().parents[1]
    title = Path(title).resolve()
    ui = title / "recomp-ui"
    if build_dir is not None and (Path(build_dir) / "CMakeCache.txt").is_file():
        cache = cmake_cache(Path(build_dir))
        for key, expected in (("RECOMP_UI_ROOT", ui), ("SNESRECOMP_ROOT", engine)):
            value = cache.get(key)
            if not value or Path(value).resolve() != expected.resolve():
                raise ValueError(f"Release build {key} must use {expected}; found {value!r}")
    for root in (title, engine, ui):
        top = subprocess.check_output(["git", "-C", str(root), "rev-parse", "--show-toplevel"],
                                      text=True).strip()
        if Path(top).resolve() != root.resolve():
            raise ValueError(f"Release source is not an initialized checkout: {root}")
        changes = subprocess.check_output(["git", "-C", str(root), "status", "--porcelain",
                                           "--untracked-files=normal", "--ignore-submodules=none"],
                                          text=True)
        if changes:
            raise ValueError(f"Release source has uncommitted changes: {root}\n{changes.rstrip()}")



def assert_source_history(title, purpose):
    engine=Path(__file__).resolve().parents[1]
    ui=title/'recomp-ui'
    from build_identity import input_tree
    def git(root,*args):
        return subprocess.check_output(['git','-C',str(root),*args],text=True).strip()
    def on_history(root,commit,tip):
        return subprocess.run(['git','-C',str(root),'merge-base','--is-ancestor',commit,tip],
                              stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL).returncode == 0
    for root in (title,engine,ui):
        default=git(root,'symbolic-ref','--quiet','refs/remotes/origin/HEAD')
        commit=git(root,'rev-parse','HEAD')
        if purpose == 'release':
            valid=on_history(root,commit,default)
        else:
            valid=bool(git(root,'merge-base',commit,default))
        if not valid:
            raise ValueError('Source is outside its required default history: '+str(root))
    pinned_engine=git(title,'rev-parse','HEAD:snesrecomp')
    if input_tree(engine,pinned_engine,'engine') != input_tree(engine,'HEAD','engine'):
        raise ValueError('Title engine pin differs from the compiled engine inputs')
    if git(title,'rev-parse','HEAD:recomp-ui') != git(ui,'rev-parse','HEAD'):
        raise ValueError('Title UI pin differs from the actual UI checkout')


def cmake_cache(build_dir):
    result = {}
    for line in (build_dir / "CMakeCache.txt").read_text(encoding="utf-8").splitlines():
        match = re.match(r"([^#/:][^:]*):[^=]+=(.*)", line)
        if match:
            result[match[1]] = match[2]
    return result


def safe_relative(value):
    path = PurePosixPath(value)
    if path.is_absolute() or ".." in path.parts or "\\" in value or ":" in value:
        raise ValueError(f"Unsafe package path: {value}")
    return path


def is_link(path):
    return path.is_symlink() or getattr(path, "is_junction", lambda: False)()


def copy_payload(source, destination):
    if is_link(source):
        raise ValueError(f"Payload must not follow symlinks: {source}")
    if source.is_dir():
        for child in source.iterdir():
            copy_payload(child, destination / child.name)
    elif source.is_file():
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, destination)
    else:
        raise ValueError(f"Required payload missing: {source}")


def tree_files(root):
    """Read only this declared tree, without following links."""
    if is_link(root):
        raise ValueError(f"Release data must not follow symlinks: {root}")
    if root.is_file():
        return {"": root}
    if not root.is_dir():
        raise ValueError(f"Required release data missing: {root}")
    result = {}
    for child in sorted(root.iterdir()):
        for relative, source in tree_files(child).items():
            result[(PurePosixPath(child.name) / relative).as_posix()] = source
    return result


def tracked_tree(title, value):
    relative = safe_relative(value)
    if not relative.parts:
        raise ValueError("Release data must name a file or directory inside the title")
    source = title.joinpath(*relative.parts)
    if not source.resolve().is_relative_to(title.resolve()):
        raise ValueError(f"Release data leaves the title: {value}")
    parent = source
    while parent != title:
        if is_link(parent):
            raise ValueError(f"Release data must not follow symlinks: {parent}")
        parent = parent.parent
    files = tree_files(source)
    tracked = set(subprocess.check_output([
        "git", "--literal-pathspecs", "-C", str(title), "ls-files", "-z", "--", relative.as_posix()
    ]).decode("utf-8").rstrip("\0").split("\0")) - {""}
    actual = {path.relative_to(title).as_posix() for path in files.values()}
    if actual != tracked:
        raise ValueError(f"Release data must exactly match tracked files: {value}; "
                         f"untracked={sorted(actual - tracked)}, missing={sorted(tracked - actual)}")
    return files


def title_payloads(title, metadata):
    result = []
    for item in metadata.get("payload", []):
        if item.get("source", "title") != "title":
            raise ValueError("Payload source must be 'title'; build-tree payloads are not releasable")
        files = tracked_tree(title, item["path"])
        destination = safe_relative(item.get("destination", item["path"]))
        result.append((files, destination))
    return result


def matching_tree(expected, actual, description):
    if expected.keys() != actual.keys():
        raise ValueError(f"{description} file list differs: "
                         f"extra={sorted(actual.keys() - expected.keys())}, "
                         f"missing={sorted(expected.keys() - actual.keys())}")
    for name, source in expected.items():
        if source.read_bytes() != actual[name].read_bytes():
            raise ValueError(f"{description} content differs: {name}")


def catalog_sources(title, metadata):
    files = tracked_tree(title, metadata["mods"])
    if "state.toml" in files:
        raise ValueError("Local mod selections must not be part of the release catalog")
    return files


def stage_catalog(title, build_dir, stage, metadata):
    if metadata["mods"] == "NONE":
        return
    sources = catalog_sources(title, metadata)
    built_root = build_dir / "mods/preloaded"
    built = tree_files(built_root) if built_root.exists() else {}
    matching_tree(sources, built, "Built mod catalog")
    (stage / "mods/preloaded").mkdir(parents=True, exist_ok=True)
    for name in sources:
        copy_payload(built[name], stage / "mods/preloaded" / name)


def stage_assets(title, build_dir, stage, metadata):
    """Stage committed launcher/shader sources and explicitly declared art.

    Unlisted or ROM-derived files elsewhere in build/assets are never copied,
    regardless of extension. Check the permitted build files against source.
    """
    declarations = json.loads((build_dir / f"{metadata['executable']}-assets.json").read_text())
    for item in declarations:
        source = Path(item["source"])
        relative = safe_relative(item["destination"])
        if is_link(source):
            raise ValueError(f"Asset source must not be a symlink: {source}")
        subprocess.run(["git", "--literal-pathspecs", "-C", str(source.parent), "ls-files",
                        "--error-unmatch", "--", source.name],
                       check=True, stdout=subprocess.DEVNULL)
        built = build_dir / "assets" / relative
        if not built.is_file() or built.read_bytes() != source.read_bytes():
            raise ValueError(f"Staged asset differs from its declared source: {relative}")
        copy_payload(built, stage / "assets" / relative)


def assert_catalog(title, metadata, stage):
    if metadata["mods"] == "NONE":
        if (stage / "mods/preloaded").exists():
            raise ValueError("Unexpected catalog for a title declaring mods NONE")
        return
    matching_tree(catalog_sources(title, metadata), tree_files(stage / "mods/preloaded"),
                  "Packaged mod catalog")


def assert_clean(stage, metadata, licensed_media=()):
    forbidden = (*FORBIDDEN, *metadata.get("forbid", []))
    magic = {b"fLaC": "extracted audio", b"MSU1": "MSU image", b"NES\x1a": "NES image"}
    for signature, description in metadata.get("forbid_magic", {}).items():
        magic[bytes.fromhex(signature)] = description
    for source in stage.rglob("*"):
        if source.is_symlink():
            raise ValueError(f"Symlink in release: {source}")
        if not source.is_file():
            continue
        relative = source.relative_to(stage).as_posix()
        if any(fnmatch.fnmatchcase(relative.lower(), p.lower()) or
               fnmatch.fnmatchcase(source.name.lower(), p.lower()) for p in forbidden):
            raise ValueError(f"Forbidden release content: {relative}")
        with source.open("rb") as stream:
            header = stream.read(512)
        for signature, description in magic.items():
            if header.startswith(signature) and not (signature == b"MSU1" and relative in licensed_media):
                raise ValueError(f"Forbidden {description}: {relative}")


def assert_no_build_paths(executable, paths):
    blob = executable.read_bytes().lower()
    for path in paths:
        for form in {str(path), str(path).replace("\\", "/"), str(path).replace("/", "\\")}:
            if len(form) < 8:
                continue
            if any(form.lower().encode(encoding) in blob for encoding in ("utf-8", "utf-16-le")):
                raise ValueError(f"Executable contains a build-machine path: {form}")


def bundle_notices(build_dir, stage):
    """Carry the notices from the dependencies used by this CMake build."""
    engine = Path(__file__).resolve().parents[1]
    cache = cmake_cache(build_dir)
    roots = {"snesrecomp": engine}
    ui = Path(cache.get("RECOMP_UI_ROOT", ""))
    if not ui.is_dir() or not (ui / "LICENSE").is_file():
        raise ValueError("Built recomp-ui source and LICENSE are required for packaging")
    roots["recomp-ui"] = ui
    font_notice = ui / 'assets/common/fonts/NOTICE.md'
    if (ui / 'assets/common/fonts').is_dir():
        if not font_notice.is_file():
            raise ValueError('Shared font attribution notice is required')
        copy_payload(font_notice, stage / 'licenses/fonts/NOTICE.md')
        for source in (engine / 'tools/release/licenses/fonts').iterdir():
            if source.is_file():
                copy_payload(source, stage / 'licenses/fonts' / source.name)
    for key, value in cache.items():
        if key.endswith("_SOURCE_DIR") and Path(value).is_dir():
            roots.setdefault(key[:-11], Path(value))
    seen = set()
    for name, root in roots.items():
        root = root.resolve()
        if root in seen:
            continue
        seen.add(root)
        for source in root.iterdir():
            if source.is_file() and re.match(r"^(LICEN[CS]E|COPYING|NOTICE|OFL|THIRD.PARTY)", source.name, re.I):
                copy_payload(source, stage / "licenses" / name / source.name)
    imgui = ui / "src/third_party/imgui/LICENSE.txt"
    if imgui.is_file():
        copy_payload(imgui, stage / "licenses/imgui/LICENSE.txt")


def stage_content_helpers(title, build_dir, stage, metadata):
    """Stage each verified frozen helper with its recorded and attributed notices."""
    for source, relative in built_helpers(title, build_dir, metadata):
        if len(relative.parts) == 1:
            assert_no_build_paths(source, (title, build_dir, Path(__file__).resolve().parents[1]))
        copy_payload(source, stage / relative)
    stage_helper_notices(build_dir, stage, metadata)


def stage_helper_notices(build_dir, stage, metadata):
    """Attribute every native module inside each frozen helper; fail closed.

    Runs in the environment that froze the helpers, after the helper and its
    recorded notices are staged. Package-time only: the helper build record
    and its source digest stay unchanged.
    """
    helpers = metadata.get('content_helpers', [])
    if not helpers:
        return
    python = json.loads((build_dir / 'build-python.json').read_text())['executable']
    for item in helpers:
        leaf = item['name'] + ('.exe' if os.name == 'nt' else '')
        extra = []
        if item.get('compression'):
            binding = build_dir / 'content-helpers' / item['name'] / 'compression/python'
            extra = ['--compression-dir', str(binding)]
        subprocess.run([python, '-B', str(Path(__file__).with_name('release') / 'helper_notices.py'),
                        '--helper', str(stage / leaf),
                        '--notices', str(stage / 'licenses/content-helpers' / item['name']), *extra], check=True)


def bundle_linux_runtime(executable, stage, *, write_launcher=True):
    # Keep the system's C runtime and graphics/audio drivers. Bundle the rest
    # of the ELF dependency closure resolved for this build, including SDL.
    system = re.compile(r"^(linux-vdso|ld-linux|lib(c|m|dl|pthread|rt|resolv|util)\.so|lib(GL|EGL|GLX|GLdispatch|vulkan|drm|asound|pulse|wayland|X11|xcb))")
    pending, copied, libraries = [executable], set(), {}
    while pending:
        result = subprocess.run(["ldd", str(pending.pop())], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=True)
        for line in result.stdout.splitlines():
            if "not found" in line:
                raise ValueError(f"Unresolved ELF dependency: {line.strip()}")
            match = re.match(r"\s*(\S+)\s+=>\s+(/\S+)", line)
            if not match or system.match(match[1]) or match[1] in copied:
                continue
            copied.add(match[1])
            destination = stage / "lib" / match[1]
            destination.parent.mkdir(exist_ok=True)
            shutil.copy2(Path(match[2]).resolve(), destination)
            libraries[match[1]] = Path(match[2])
            pending.append(destination)
    from release.linux_notices import collect_linux_notices
    collect_linux_notices(stage, libraries)
    if write_launcher:
        launcher = stage / "Run.sh"
        launcher.write_text('#!/bin/sh\nset -eu\ncd -- "$(dirname -- "$0")"\n'
                            'export LD_LIBRARY_PATH="$PWD/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"\n'
                            f'exec "./{executable.name}" "$@"\n', encoding="utf-8")
        launcher.chmod(0o755)



def package(title, build_dir, stage, output, metadata, runtime_dirs, content=None, appimage=False, original_image=None, purpose="release"):
    if purpose not in ("release", "review"):
        raise ValueError("Unknown package purpose")
    title, build_dir, stage, output = (Path(p).resolve() for p in (title, build_dir, stage, output))
    assert_release_sources(title, build_dir)
    assert_source_history(title, purpose)
    if purpose == "review" and not output.name.endswith((".review.zip", ".review.tar.gz")):
        raise ValueError("A private review archive must use a .review name")
    payloads = title_payloads(title, metadata)
    if cmake_cache(build_dir).get("SNESRECOMP_GAMEPLAY_CONTROL", "OFF").upper() not in ("OFF", "FALSE", "NO", "0", ""):
        raise ValueError("Player packages require gameplay controls off; rebuild with SNESRECOMP_GAMEPLAY_CONTROL=OFF")

    if os.name == "nt" and any(p.drive.lower() == "c:" for p in (stage, output)):
        raise ValueError("Choose release paths outside C:")
    profile = json.loads((build_dir / "snesrecomp-profile-Release.json").read_text())
    receipt = json.loads((build_dir / f"{metadata['executable']}-package-Release.json").read_text())
    for record in (profile, receipt):
        if record["profile"] != "release" or record["engine_path"] != "hle" or record["debug_rings"]:
            raise ValueError("A release requires the optimized HLE profile with debug rings off")
    if profile["configuration"] != "Release" or profile["optimization"] != "-O3":
        raise ValueError("Refusing a quick/debug build tree")
    if bool(profile.get("private_review")) != bool(receipt.get("private_review")):
        raise ValueError("Review profile and executable stamps disagree")
    if purpose == "release" and (profile.get("private_review") or profile.get("standard_review") or
            profile.get("build_purpose", "player") != "player" or
            cmake_cache(build_dir).get("SNESRECOMP_BUILD_PURPOSE", "player") != "player"):
        raise ValueError("Private native review controls cannot ship in a player release")
    version = (title / "VERSION").read_text().strip()
    if receipt["version"] != version:
        raise ValueError("Build version differs from VERSION")
    executable = build_dir / receipt["executable"]
    from build_identity import sources,verify,verify_recorded_inputs
    engine=Path(__file__).resolve().parents[1]
    compiled=verify(build_dir,sources(title,engine,title/'recomp-ui'),executable)
    verify_recorded_inputs(compiled,title,engine,title/'recomp-ui')
    if version.encode() not in executable.read_bytes():
        raise ValueError("Executable does not contain the required version stamp")
    assert_no_build_paths(executable, (title, build_dir, Path(__file__).resolve().parents[1]))
    # Existing stages and archives are preserved; a caller supplies a fresh
    # destination, then replaces a delivered archive only after verification.
    stage.mkdir(parents=True, exist_ok=False)
    (stage/"SOURCE.json").write_text(json.dumps({"purpose":purpose,
        "release_eligible":purpose == "release", "compiled":compiled},indent=2)+"\n",encoding="utf-8")
    if purpose == "review":
        (stage/"REVIEW-NOTICE.txt").write_text("Private optimized review candidate. Not for publication or distribution.\n",encoding="utf-8")
    if output.exists():
        raise ValueError(f"Output already exists: {output}")
    copy_payload(executable, stage / executable.name)
    native_helpers = metadata.get('native_helpers', [])
    if native_helpers:
        recorded = json.loads((build_dir / 'native-helpers.json').read_text())
        for name in native_helpers:
            if not re.fullmatch(r'[A-Za-z0-9_-]+', name):
                raise ValueError('Invalid native helper target')
            leaf = name + ('.exe' if os.name == 'nt' else '')
            source = build_dir / leaf
            if source.is_symlink() or hashlib.sha256(source.read_bytes()).hexdigest() != recorded.get(leaf):
                raise ValueError(f'Native helper differs from its source build: {leaf}')
            assert_no_build_paths(source, (title, build_dir, Path(__file__).resolve().parents[1]))
            copy_payload(source, stage / leaf)
    stage_content_helpers(title, build_dir, stage, metadata)
    stage_assets(title, build_dir, stage, metadata)
    stage_catalog(title, build_dir, stage, metadata)
    for name in ("config.ini", "logging.ini", "keybinds.ini", "README.md", "LICENSE", "LICENSE.md", "COPYING"):
        source = title / name
        if source.is_file():
            tracked_tree(title, name)
            copy_payload(source, stage / name)
    for files, destination in payloads:
        for relative, source in files.items():
            copy_payload(source, stage.joinpath(*destination.parts) / relative)
    from generated_content import stage as stage_content
    generated=stage_content(content,stage)
    media=metadata.get('generated_content',{}).get('licensed_media',[])
    licensed_media={name for name in generated if any(fnmatch.fnmatchcase(name,p) for p in media)}
    if os.name == "nt":
        bundle_windows_runtime(stage, [build_dir, *runtime_dirs],
                               compiler=Path(cmake_cache(build_dir)['CMAKE_C_COMPILER']))
    elif sys.platform.startswith("linux"):
        bundle_linux_runtime(stage / executable.name, stage)
        for name in native_helpers:
            bundle_linux_runtime(stage / name, stage, write_launcher=False)
    elif sys.platform == "darwin":
        argv=[sys.executable,str(Path(__file__).parent/'release/bundle_macos_runtime.py'),str(stage),
              '--build',str(build_dir),'--notices',str(stage/'licenses'),'--executable',executable.name]
        for helper in metadata.get('content_helpers',[]):argv+=['--skip',helper['name']]
        subprocess.run(argv,check=True)
        launcher=stage/(metadata['name']+'.command')
        launcher.write_text('#!/bin/sh\ncd -- "$(dirname -- "$0")"\nexec "./'+executable.name+'" "$@"\n',encoding='utf-8')
        launcher.chmod(0o755)
    else:
        raise ValueError("Unsupported release platform")
    bundle_notices(build_dir, stage)
    if sys.platform.startswith("linux"):
        from release.linux_notices import collect_source_sdl
        collect_source_sdl(stage, cmake_cache(build_dir))
    # Provenance, declared payloads, extension rules, hashes and notices above
    # govern the package. Original-byte/window scans are intentionally absent.
    if appimage:
        if not sys.platform.startswith('linux'):raise ValueError('Package AppImages on Linux')
        image=stage/(metadata['name']+'.AppImage')
        env=dict(os.environ,SNES_RELEASE_NAME=metadata['name'],SNES_RELEASE_TITLE=str(title),SNES_RELEASE_PYTHON=sys.executable,
            SNES_RELEASE_COVER=str(title/metadata['cover']),
            SNES_RELEASE_NATIVE_HELPERS=' '.join(native_helpers),
            SNES_RELEASE_FROZEN_HELPERS=' '.join(item['name'] for item in metadata.get('content_helpers',[])))
        subprocess.run(['bash',str(Path(__file__).parent/'release/package_appimage.sh'),
            '--build',str(build_dir),'--assets',str(stage/'assets'),'--notices',str(stage/'licenses'),
            '--output',str(image),'--exe',executable.name],env=env,check=True)
        executable_in_stage=stage/executable.name
        executable_in_stage.unlink()
        for name in native_helpers:
            (stage/name).unlink()
        for item in metadata.get('content_helpers',[]):(stage/item['name']).unlink()
        (stage/'Run.sh').unlink(missing_ok=True)
    assert_catalog(title, metadata, stage)
    assert_clean(stage, metadata, licensed_media)
    hashes = {p.relative_to(stage).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
              for p in sorted(stage.rglob("*")) if p.is_file()}
    if os.name != "nt":
        for relative in hashes:
            if Path(relative).suffix in (".command", ".sh"):
                (stage / relative).chmod(0o755)
    output.parent.mkdir(parents=True, exist_ok=True)
    if os.name == "nt" or sys.platform == "darwin":
        with zipfile.ZipFile(output, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as archive:
            for relative in hashes:
                archive.write(stage / relative, relative)
        with zipfile.ZipFile(output) as archive:
            if set(archive.namelist()) != set(hashes) or archive.testzip():
                raise ValueError("Archive read-back failed")
            for relative, digest in hashes.items():
                if hashlib.sha256(archive.read(relative)).hexdigest() != digest:
                    raise ValueError(f"Archive content differs: {relative}")
    else:
        with tarfile.open(output, "x:gz") as archive:
            for relative in hashes:
                archive.add(stage / relative, arcname=relative, recursive=False)
        with tarfile.open(output, "r:gz") as archive:
            if set(archive.getnames()) != set(hashes):
                raise ValueError("Archive read-back names differ")
            for relative, digest in hashes.items():
                if hashlib.sha256(archive.extractfile(relative).read()).hexdigest() != digest:
                    raise ValueError(f"Archive content differs: {relative}")
    print(f"Verified {output}: {len(hashes)} files, SHA256 {hashlib.sha256(output.read_bytes()).hexdigest()}")


def release_definitions(private_review_controls):
    definitions = ["-DSNESRECOMP_GAMEPLAY_CONTROL=OFF",
                   "-DSNESRECOMP_PRIVATE_REVIEW=" + ("ON" if private_review_controls else "OFF")]
    if sys.platform.startswith("linux"):
        # Use the engine's pinned SDL3 release, not whatever this machine has
        # installed: a hand-built copy has no source or notice to name.
        definitions.append("-DCMAKE_DISABLE_FIND_PACKAGE_SDL3=ON")
    return tuple(definitions)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--title", type=Path, default=Path.cwd())
    parser.add_argument("--rom", type=Path, required=True)
    parser.add_argument("--metadata", help="title-relative variant metadata (default: title.json)")
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--cache", type=Path, required=True)
    parser.add_argument("--stage", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--content-input",action="append",default=[],help="Declared original content input ID=PATH")
    parser.add_argument("--content-variant",help="Declared content edition; defaults to the release edition")
    parser.add_argument("--appimage",action="store_true",help="Preserve the existing Linux AppImage format")
    parser.add_argument("--purpose", choices=("release","review"), default="release")
    parser.add_argument("--private-review-controls", action="store_true", help="Compile nonpublishable native review controls; requires --purpose review")
    parser.add_argument("--package-only",action="store_true",help="Package an existing source-matched release build")
    parser.add_argument("--runtime-dir", type=Path, action="append", default=[])
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--cmake", default=shutil.which("cmake") or "cmake")
    args = parser.parse_args()
    if args.private_review_controls and args.purpose != "review":
        parser.error("Private review controls require --purpose review")
    args.title = args.title.resolve()
    assert_release_sources(args.title, args.build_dir)
    tracked_tree(args.title, args.metadata or "title.json")
    metadata_path = (args.title / (args.metadata or "title.json")).resolve()
    if not metadata_path.is_relative_to(args.title):
        raise ValueError("Title metadata must stay inside its checkout")
    title_payloads(args.title, json.loads(metadata_path.read_text(encoding="utf-8")))
    for stamp in args.build_dir.glob("snesrecomp-profile-*.json"):
        if json.loads(stamp.read_text())["profile"] != "release":
            raise ValueError("This is a quick build tree; choose a separate release build directory")
    metadata=json.loads(metadata_path.read_text(encoding="utf-8"))
    base_python = helper_python.require(args.title, metadata, args.cache, args.build_dir, args.package_only)
    variant=args.content_variant or metadata.get('generated_content',{}).get('release_default')
    if not args.package_only:
        metadata = build(args.title, args.rom, args.build_dir, args.cache,
                         profile="release", purpose="developer" if args.purpose == "review" else "player",
                         engine_path="hle", jobs=args.jobs, cmake=args.cmake,
                         metadata_file=args.metadata, content_inputs=args.content_input, content_variant=variant,
                         base_python=base_python,
                         definitions=release_definitions(args.private_review_controls))
    from generated_content import prepare
    content=prepare(args.title,args.build_dir,args.rom,metadata,variant=variant,inputs=args.content_input)
    assert_release_sources(args.title, args.build_dir)
    runtime_dirs = args.runtime_dir
    if os.name == "nt" and not runtime_dirs:
        compiler = shutil.which("gcc")
        runtime_dirs = [Path(compiler).parent] if compiler else []
    package(args.title, args.build_dir, args.stage, args.output, metadata, runtime_dirs, content, args.appimage, args.rom, purpose=args.purpose)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as exc:
        print(f"package_game: {exc}", file=sys.stderr)
        raise SystemExit(1)
