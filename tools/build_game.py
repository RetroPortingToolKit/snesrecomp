#!/usr/bin/env python3
"""Build a title from its recursive source checkout and an original ROM.

The cache is shared by titles: compiler objects, Cargo, downloads and temporary
files all live there. Generated program code belongs only to the build tree.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
from pathlib import Path
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import helper_python

ENGINE = Path(__file__).resolve().parents[1]
NATIVE_MODULE_EMITTER = ('--instruction-blocks', '--region-paced', '--aot-resume')


def run(argv, *, cwd, env):
    print("+ " + subprocess.list2cmdline([str(v) for v in argv]), flush=True)
    subprocess.run([str(v) for v in argv], cwd=cwd, env=env, check=True)


def tracked_inputs(root, paths):
    """Tracked files under PATHS of ROOT. A path inside a nested checkout (a
    derived title's base title, a submodule) is listed by that checkout."""
    files = []
    plain = []
    for path in paths:
        where = root / path
        folder = where if where.is_dir() else where.parent
        if not folder.is_dir():
            continue
        top = Path(subprocess.check_output(["git", "rev-parse", "--show-toplevel"],
                                           cwd=folder).decode().strip()).resolve()
        if top == root.resolve():
            plain.append(path)
            continue
        result = subprocess.check_output(
            ["git", "ls-files", "-z", "--", where.resolve().relative_to(top).as_posix()], cwd=top)
        files += [top / os.fsdecode(p) for p in result.split(b"\0") if p]
    if plain:
        result = subprocess.check_output(
            ["git", "ls-files", "-z", "--", *plain], cwd=root)
        files = [root / os.fsdecode(p) for p in result.split(b"\0") if p] + files
    return files


def generation_key(title, rom, metadata):
    digest = hashlib.sha256()
    # Only metadata consumed by generation participates; a cover, catalog or
    # package payload edit must not regenerate the ROM program.
    digest.update(json.dumps({"cfg_dir": metadata.get("cfg_dir", "recomp"),
        "native_modules": metadata.get("native_modules", []),
        "native_module_emitter": NATIVE_MODULE_EMITTER if metadata.get("native_modules") else []}, sort_keys=True).encode())
    requirements = title / "build-requirements.txt"
    if requirements.is_file():
        digest.update(requirements.read_bytes())
    with rom.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
    cfg_dir = metadata.get("cfg_dir", "recomp")
    title_paths = [cfg_dir, "profiles", "tools", "rom_identity.txt"]
    # Host entry discovery reads the recipe's source roots as well as cfgs.
    # Ignored generated output is excluded by git ls-files.
    sys.path.insert(0, str(ENGINE))
    from tools.generation_recipe import load_recipe
    from tools.native_modules import declarations
    for module in declarations(title, metadata):
        title_paths.append(module.get('cfg_dir', cfg_dir))
        title_paths.extend(p['file'] for p in module.get('image_overlays', []))
        title_paths.extend(module.get('profiles', []))
    recipe = load_recipe(title / cfg_dir)
    if recipe:
        title_paths.extend(recipe.data.get("inputs", []))
        for root in recipe.data.get("source_roots", []):
            title_paths.append(recipe.local(root).relative_to(title).as_posix())
    for root, paths in ((ENGINE, ("tools", "recompiler", "recompiler-rs/src")),
                        (title, tuple(title_paths))):
        for path in tracked_inputs(root, paths):
            # Tracked generated declarations from older checkouts are not
            # inputs; the cfg and symbols reproduce them.
            if path.name == "funcs.h" or not path.is_file() or (
                    root == ENGINE and path.name in
                    ("build_game.py", "package_game.py", "title_sources.py", "build_requirements.cmake")):
                continue
            digest.update(path.relative_to(root).as_posix().encode())
            digest.update(path.read_bytes())
    return digest.hexdigest()


def build_python(title, cache, cmake, env, base=None):
    """The title's pinned environment, on the given interpreter or this one."""
    requirements = title / "build-requirements.txt"
    base = Path(base or sys.executable)
    if not requirements.is_file():
        return base
    version = sys.version if base == Path(sys.executable) else json.dumps(helper_python.probe(base), sort_keys=True)
    identity = (sys.platform + version + str(base.resolve())).encode()
    key = hashlib.sha256(identity + requirements.read_bytes()).hexdigest()[:20]
    directory = cache / "python" / key
    directory.parent.mkdir(parents=True, exist_ok=True)
    python = directory / ("Scripts/python.exe" if os.name == "nt" else "bin/python")
    run([cmake, f"-DBASE_PYTHON={base}", f"-DVENV_DIR={directory}",
         f"-DVENV_PYTHON={python}", f"-DREQUIREMENTS={requirements}",
         f"-DPIP_CACHE={cache / 'pip'}", "-P", ENGINE / "tools/build_requirements.cmake"],
        cwd=title, env=env)
    return python


def build(title, rom, build_dir, cache, *, profile="quick", purpose="player", engine_path="hle",
          jobs=2, cmake="cmake", definitions=(), metadata_file=None, generate_only=False, content_inputs=(), content_variant=None, base_python=None):
    title, rom, build_dir, cache = (Path(p).expanduser().resolve()
                                   for p in (title, rom, build_dir, cache))
    if title.is_relative_to(build_dir):
        raise ValueError("The build directory must not be the title checkout or contain it")
    if os.name == "nt" and any(p.drive.lower() == "c:" for p in (build_dir, cache)):
        raise ValueError("Choose build and cache directories outside C:")
    metadata_path = (title / (metadata_file or "title.json")).resolve()
    if not metadata_path.is_relative_to(title):
        raise ValueError("Title metadata must stay inside its checkout")
    metadata = json.loads(metadata_path.read_text(encoding="utf-8"))
    native_helpers = metadata.get('native_helpers', [])
    if (not isinstance(native_helpers, list) or any(not isinstance(name, str) or not re.fullmatch(r'[A-Za-z0-9_-]+', name)
                for name in native_helpers) or
            len(native_helpers) != len(set(native_helpers))):
        raise ValueError('Invalid declared native helper targets')
    if not rom.is_file():
        raise ValueError(f"Original ROM not found: {rom}")
    for directory in (build_dir, cache, cache / "tmp", cache / "cargo", cache / "ccache", cache / "downloads"):
        directory.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, TEMP=str(cache / "tmp"), TMP=str(cache / "tmp"),
               TMPDIR=str(cache / "tmp"), XDG_CACHE_HOME=str(cache),
               CARGO_HOME=str(cache / "cargo"),
               CARGO_TARGET_DIR=str(cache / "recompiler-target"),
               CARGO_BUILD_JOBS=str(jobs), CCACHE_DIR=str(cache / "ccache"),
               CCACHE_BASEDIR=str(title.parent), PYTHONDONTWRITEBYTECODE="1")
    if base_python is None and profile == "release" and not generate_only and metadata.get("content_helpers"):
        # The packager requires this interpreter; a build that is never
        # packaged may still use another one.
        try:
            base_python = helper_python.select(cache)
        except (OSError, ValueError) as error:
            print(f"build_game: this build cannot be packaged: {error}", flush=True)
    python = build_python(title, cache, cmake, env, base_python)
    (build_dir/'build-python.json').write_text(json.dumps({'executable':str(python)}),encoding='utf-8')
    generated = (build_dir / metadata.get("generated_dir", "generated")).resolve()
    if not generated.is_relative_to(build_dir):
        raise ValueError("Generated output must stay inside the build directory")
    receipt = build_dir / "generation-input.sha256"
    key = generation_key(title, rom, metadata)
    if not receipt.is_file() or receipt.read_text().strip() != key or not (generated / "dispatch_v2.c").is_file():
        run([python, "-B", ENGINE / "tools/regen_project.py", "--project-root", title,
             "--rom", rom, "--cfg-dir", metadata.get("cfg_dir", "recomp"),
             "--out-dir", generated, "--funcs-h", generated / "funcs.h", "--no-tests"],
            cwd=title, env=env)
        receipt.write_text(key + "\n", encoding="ascii")
    from tools.native_modules import declarations
    from tools.rom_identity import parse
    modules = declarations(title, metadata)
    original_identity = parse(title / metadata['identity']) if modules else {}
    for module in modules:
        output = build_dir / 'native-modules' / module['id']
        module_receipt = output / 'generation-input.sha256'
        if (module_receipt.is_file() and module_receipt.read_text().strip() == key
                and (output / 'module_namespace.h').is_file()
                and (output / 'module_v2.c').is_file()):
            continue
        # A namespaced module needs declarations beside its cfgs. Keep this
        # generated header in the build tree; titles must not commit funcs.h.
        source_cfg=title/module.get('cfg_dir',metadata.get('cfg_dir','recomp'))
        module_cfg=build_dir/'native-module-cfg'/module['id']
        module_cfg.mkdir(parents=True,exist_ok=True)
        # sync_symbols globs bank*.cfg. A deleted/renamed source bank must not
        # remain a generation input from a previous incremental invocation.
        module_inputs=tracked_inputs(title,[source_cfg.relative_to(title).as_posix()])
        live_banks={p.name for p in module_inputs if p.parent==source_cfg and p.match('bank*.cfg') and p.is_file()}
        for previous in module_cfg.glob('bank*.cfg'):
            if previous.is_symlink():raise ValueError('Module cfg must not follow links')
            if previous.name not in live_banks:previous.unlink()
        for source in module_inputs:
            if source.name=='funcs.h' or not source.is_file():continue
            target=module_cfg/source.relative_to(source_cfg)
            target.parent.mkdir(parents=True,exist_ok=True)
            shutil.copy2(source,target)
        run([python,'-B',ENGINE/'tools/v2_sync_funcs_h.py','--cfg-dir',module_cfg,
             '--out',module_cfg/'funcs.h'],cwd=title,env=env)
        argv = [python, '-B', ENGINE / 'tools/v2_emit.py', '--rom', rom,
            '--cfg-dir', module_cfg,
            '--out-dir', output,
            '--analysis-backend', 'native', *NATIVE_MODULE_EMITTER,
            '--module-id', module['id'],
            '--module-prefix', module['prefix']]
        for name in ('cfg_roots', 'no_host_root_scan'):
            if module.get(name, False):
                argv.append('--' + name.replace('_', '-'))
        for profile_manifest in module.get('profiles', []):
            argv += ['--profile-manifest', title / profile_manifest]
        overlays = module.get('image_overlays', [])
        if overlays:
            argv += ['--image-original-sha256', original_identity['expected_sha256']]
        for overlay in overlays:
            argv += ['--image-overlay', title / overlay['file'],
                     '--image-overlay-sha256', overlay['sha256']]
        run(argv, cwd=title, env=env)
        module_receipt.write_text(key + '\n', encoding='ascii')
    if generate_only:
        return metadata
    configuration = "Debug" if profile == "quick" else "Release"
    configure = [cmake, "-S", title, "-B", build_dir, "-G", "Ninja",
                 f"-DCMAKE_BUILD_TYPE={configuration}", "-DBUILD_TESTING=OFF",
                 f"-DSNESRECOMP_ROOT={ENGINE.as_posix()}",
                 f"-DSNESRECOMP_BUILD_PROFILE={profile}",
                 f"-DSNESRECOMP_BUILD_PURPOSE={purpose}",
                 f"-DSNESRECOMP_ENGINE_PATH={engine_path}",
                 f"-DSNESRECOMP_GENERATED_DIR={generated.as_posix()}",
                 f"-DSNESRECOMP_SELECTED_EXECUTABLE={metadata['executable']}",
                 f"-DFETCHCONTENT_BASE_DIR={(build_dir / '_deps').as_posix()}",
                 f"-DSNESRECOMP_DEPENDENCY_SOURCE_CACHE={(cache / 'downloads').as_posix()}",
                 f"-DPython3_EXECUTABLE={python.as_posix()}"]
    ninja = shutil.which("ninja")
    if ninja:
        configure.append(f"-DCMAKE_MAKE_PROGRAM={Path(ninja).as_posix()}")
    ccache = shutil.which("ccache")
    if ccache:
        configure += [f"-DCMAKE_{lang}_COMPILER_LAUNCHER={Path(ccache).as_posix()}" for lang in ("C", "CXX")]
    if os.name == "nt":
        for language, compiler in (("C", "gcc"), ("CXX", "g++")):
            path = shutil.which(compiler)
            if not path:
                raise ValueError("MinGW GCC and G++ must be on PATH")
            configure.append(f"-DCMAKE_{language}_COMPILER={Path(path).as_posix()}")
    for definition in definitions:
        if not definition.startswith("-D") or any(
                definition.startswith(f"-D{key}=") for key in
                ("SNESRECOMP_BUILD_PROFILE", "SNESRECOMP_BUILD_PURPOSE", "SNESRECOMP_ENGINE_PATH", "CMAKE_BUILD_TYPE")):
            raise ValueError(f"Use the named profile/path arguments: {definition}")
        configure.append(definition)
    from build_identity import sources,save
    from title_sources import resolve
    ui=None
    for definition in definitions:
        if definition.startswith('-DRECOMP_UI_ROOT='):ui=definition.split('=',1)[1]
    checkouts=resolve(title,metadata,ui)
    ui,base=checkouts.ui,checkouts.base
    source_identity=sources(title,ENGINE,ui,base)
    run(configure, cwd=title, env=env)
    run([cmake, "--build", build_dir, "--config", configuration, "--target",
         metadata["executable"], *native_helpers, "--parallel", jobs], cwd=title, env=env)
    if sources(title,ENGINE,ui,base)!=source_identity:
        raise ValueError('Sources changed while the candidate was compiling')
    executable=build_dir/(metadata.get('program_name',metadata['executable'])+('.exe' if os.name=='nt' else ''))
    save(build_dir,source_identity,executable)
    helpers = {}
    for name in native_helpers:
        binary = build_dir / (name + ('.exe' if os.name == 'nt' else ''))
        helpers[binary.name] = hashlib.sha256(binary.read_bytes()).hexdigest()
    if helpers:
        (build_dir / 'native-helpers.json').write_text(json.dumps(helpers, sort_keys=True), encoding='utf-8')
    # Local build convenience only. A release packager never stages this file.
    from generated_content import prepare
    content=prepare(title,build_dir,rom,metadata,variant=content_variant,inputs=content_inputs,python=python)
    if content:
        (build_dir/'generated-content-current.json').write_text(json.dumps({'root':str(content)}),encoding='utf-8')
    write_rom_hint(build_dir, metadata, rom)
    return metadata


def write_rom_hint(build_dir, metadata, rom):
    """Remember the ROM where the executable reads it: rom.cfg in its writable
    folder (data_dir, host_paths.h), else beside it. A pick already remembered
    there stays."""
    from package_game import writable_dir
    hint = build_dir / writable_dir(metadata) / "rom.cfg"
    if not hint.exists():
        hint.parent.mkdir(parents=True, exist_ok=True)
        hint.write_text(str(rom) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--title", type=Path, default=Path.cwd())
    parser.add_argument("--rom", type=Path, required=True)
    parser.add_argument("--metadata", help="title-relative variant metadata (default: title.json)")
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--cache", type=Path, required=True)
    parser.add_argument("--profile", choices=("quick", "release"), default="quick")
    parser.add_argument("--purpose", choices=("player", "developer"), default="player")
    parser.add_argument("--engine-path", choices=("hle", "lle", "qa-stop"), default="hle")
    parser.add_argument("--content-input",action="append",default=[],help="Declared original content input ID=PATH")
    parser.add_argument("--content-variant",help="Declared content edition")
    parser.add_argument("--generate-only", action="store_true", help="Prepare stock and declared native modules without compiling")
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--cmake", default=shutil.which("cmake") or "cmake")
    parser.add_argument("--define", action="append", default=[])
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    build(args.title, args.rom, args.build_dir, args.cache, profile=args.profile, purpose=args.purpose,
          engine_path=args.engine_path, jobs=args.jobs, cmake=args.cmake, definitions=args.define,
          metadata_file=args.metadata, generate_only=args.generate_only,
          content_inputs=args.content_input, content_variant=args.content_variant)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        print(f"build_game: {exc}", file=sys.stderr)
        raise SystemExit(1)
