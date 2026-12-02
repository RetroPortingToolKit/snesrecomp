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


FORBIDDEN = ("*.sfc", "*.smc", "*.rom", "*.bin", "*.iso", "*.chd", "*.cue",
             "*.gpr", "*.rep/*", "*/funcs.h", "*/dispatch_v2.c", "*.pdb",
             "rom.cfg", "*.srm", "*.state", "*.sav", "*toolchain*", "*emulator*.exe")


def assert_release_sources(title):
    """Refuse changed source before starting an optimized release build."""
    engine = Path(__file__).resolve().parents[1]
    for root in (Path(title).resolve(), engine, Path(title).resolve() / "recomp-ui"):
        top = subprocess.check_output(["git", "-C", str(root), "rev-parse", "--show-toplevel"],
                                      text=True).strip()
        if Path(top).resolve() != root.resolve():
            raise ValueError(f"Release source is not an initialized checkout: {root}")
        changes = subprocess.check_output(["git", "-C", str(root), "status", "--porcelain",
                                           "--untracked-files=normal", "--ignore-submodules=none"],
                                          text=True)
        if changes:
            raise ValueError(f"Release source has uncommitted changes: {root}\n{changes.rstrip()}")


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


def copy_payload(source, destination):
    if source.is_symlink():
        raise ValueError(f"Payload must not follow symlinks: {source}")
    if source.is_dir():
        for child in source.iterdir():
            copy_payload(child, destination / child.name)
    elif source.is_file():
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, destination)
    else:
        raise ValueError(f"Required payload missing: {source}")


def stage_assets(title, build_dir, stage, metadata):
    """Stage committed launcher/shader sources and explicitly declared art.

    Unlisted or ROM-derived files elsewhere in build/assets are never copied,
    regardless of extension. Check the permitted build files against source.
    """
    declarations = json.loads((build_dir / f"{metadata['executable']}-assets.json").read_text())
    for item in declarations:
        source = Path(item["source"])
        relative = safe_relative(item["destination"])
        if source.is_symlink():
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
        return
    root = title / metadata["mods"] / "packages"
    for source in root.rglob("*"):
        if not source.is_file():
            continue
        destination = stage / "mods/preloaded/packages" / source.relative_to(root)
        if not destination.is_file() or source.read_bytes() != destination.read_bytes():
            raise ValueError(f"Packaged mod catalog differs or is missing: {source.relative_to(root)}")


def assert_clean(stage, metadata):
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
            if header.startswith(signature):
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


def bundle_linux_runtime(executable, stage):
    # Keep the system's C runtime and graphics/audio drivers. Bundle the rest
    # of the ELF dependency closure resolved for this build, including SDL.
    system = re.compile(r"^(linux-vdso|ld-linux|lib(c|m|dl|pthread|rt|resolv|util)\.so|lib(GL|EGL|GLX|GLdispatch|vulkan|drm|asound|pulse|wayland|X11|xcb))")
    pending, copied = [executable], set()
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
            pending.append(destination)
    launcher = stage / "Run.sh"
    launcher.write_text('#!/bin/sh\nset -eu\ncd -- "$(dirname -- "$0")"\n'
                        'export LD_LIBRARY_PATH="$PWD/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"\n'
                        f'exec "./{executable.name}" "$@"\n', encoding="utf-8")
    launcher.chmod(0o755)


def package(title, build_dir, stage, output, metadata, runtime_dirs):
    title, build_dir, stage, output = (Path(p).resolve() for p in (title, build_dir, stage, output))
    if os.name == "nt" and any(p.drive.lower() == "c:" for p in (stage, output)):
        raise ValueError("Choose release paths outside C:")
    profile = json.loads((build_dir / "snesrecomp-profile-Release.json").read_text())
    receipt = json.loads((build_dir / f"{metadata['executable']}-package-Release.json").read_text())
    for record in (profile, receipt):
        if record["profile"] != "release" or record["engine_path"] != "hle" or record["debug_rings"]:
            raise ValueError("A release requires the optimized HLE profile with debug rings off")
    if profile["configuration"] != "Release" or profile["optimization"] != "-O3":
        raise ValueError("Refusing a quick/debug build tree")
    version = (title / "VERSION").read_text().strip()
    if receipt["version"] != version:
        raise ValueError("Build version differs from VERSION")
    executable = build_dir / receipt["executable"]
    if version.encode() not in executable.read_bytes():
        raise ValueError("Executable does not contain the required version stamp")
    assert_no_build_paths(executable, (title, build_dir, Path(__file__).resolve().parents[1]))
    # Existing stages and archives are preserved; a caller supplies a fresh
    # destination, then replaces a delivered archive only after verification.
    stage.mkdir(parents=True, exist_ok=False)
    if output.exists():
        raise ValueError(f"Output already exists: {output}")
    copy_payload(executable, stage / executable.name)
    stage_assets(title, build_dir, stage, metadata)
    if metadata["mods"] != "NONE":
        copy_payload(build_dir / "mods/preloaded", stage / "mods/preloaded")
    for name in ("config.ini", "logging.ini", "keybinds.ini", "README.md", "LICENSE", "LICENSE.md", "COPYING"):
        source = title / name
        if source.is_file():
            copy_payload(source, stage / name)
    for item in metadata.get("payload", []):
        source_root = {"title": title, "build": build_dir}[item.get("source", "title")]
        relative = safe_relative(item["path"])
        destination = safe_relative(item.get("destination", relative.as_posix()))
        copy_payload(source_root.joinpath(*relative.parts), stage.joinpath(*destination.parts))
    if os.name == "nt":
        bundle_windows_runtime(stage, [build_dir, *runtime_dirs])
    elif sys.platform.startswith("linux"):
        bundle_linux_runtime(stage / executable.name, stage)
    else:
        raise ValueError("Release packaging is currently supported on Windows and Linux")
    bundle_notices(build_dir, stage)
    assert_catalog(title, metadata, stage)
    assert_clean(stage, metadata)
    hashes = {p.relative_to(stage).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
              for p in sorted(stage.rglob("*")) if p.is_file()}
    output.parent.mkdir(parents=True, exist_ok=True)
    if os.name == "nt":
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--title", type=Path, default=Path.cwd())
    parser.add_argument("--rom", type=Path, required=True)
    parser.add_argument("--metadata", help="title-relative variant metadata (default: title.json)")
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--cache", type=Path, required=True)
    parser.add_argument("--stage", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--runtime-dir", type=Path, action="append", default=[])
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--cmake", default=shutil.which("cmake") or "cmake")
    args = parser.parse_args()
    assert_release_sources(args.title)
    for stamp in args.build_dir.glob("snesrecomp-profile-*.json"):
        if json.loads(stamp.read_text())["profile"] != "release":
            raise ValueError("This is a quick build tree; choose a separate release build directory")
    metadata = build(args.title, args.rom, args.build_dir, args.cache,
                     profile="release", engine_path="hle", jobs=args.jobs, cmake=args.cmake,
                     metadata_file=args.metadata)
    runtime_dirs = args.runtime_dir
    if os.name == "nt" and not runtime_dirs:
        compiler = shutil.which("gcc")
        runtime_dirs = [Path(compiler).parent] if compiler else []
    package(args.title, args.build_dir, args.stage, args.output, metadata, runtime_dirs)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as exc:
        print(f"package_game: {exc}", file=sys.stderr)
        raise SystemExit(1)
