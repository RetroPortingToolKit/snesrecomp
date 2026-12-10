"""Headless ROM → C generate orchestration for UIs and launchers.

Stable entry points:
  python snesrecomp_cli.py generate ...
  python snesrecomp_cli.py verify-rom ...

Exit codes:
  0  success
  1  runtime / generation failure
  2  usage / argument error
  3  ROM verification failure
"""

from __future__ import annotations

import argparse
import contextlib
import hashlib
import io
import os
import pathlib
import tempfile
import sys
from typing import Optional, Sequence

from tools.sdk_progress import ProgressReporter
from tools.sdk_rom import RomVerifyError, verify_rom


EXIT_OK = 0
EXIT_ERROR = 1
EXIT_USAGE = 2
EXIT_VERIFY = 3


def run_tool(tool, arguments: Sequence[str]) -> int:
    """Invoke a tools.* module ``main()`` with a temporary ``sys.argv``."""
    original = sys.argv
    try:
        sys.argv = [getattr(tool, "__file__", "tool"), *arguments]
        try:
            result = tool.main()
        except SystemExit as exc:
            result = exc.code
        return int(result or 0)
    finally:
        sys.argv = original


def _resolve_under(root: Optional[pathlib.Path], value: str) -> pathlib.Path:
    path = pathlib.Path(value).expanduser()
    if not path.is_absolute() and root is not None:
        path = root / path
    return path.resolve()


def _generate(
    *,
    rom: pathlib.Path,
    cfg_dir: pathlib.Path,
    out_dir: pathlib.Path,
    funcs_h: Optional[pathlib.Path] = None,
    cfg_roots: bool = False,
    no_host_root_scan: bool = False,
    source_roots: Optional[Sequence[pathlib.Path]] = None,
    profile_manifests: Optional[Sequence[pathlib.Path]] = None,
    historical_profile_manifests: Optional[Sequence[pathlib.Path]] = None,
    legacy_profile_rom_sha256: Optional[str] = None,
    generation_recipe_digest: Optional[str] = None,
    analysis_backend: str = "native",
    instruction_blocks: bool = False,
    region_paced: bool = False,
    aot_resume: bool = False,
    emitter_options: Optional[dict] = None,
    image_overlays: Optional[Sequence[tuple[pathlib.Path, str]]] = None,
    expected_crc32: Optional[str] = None,
    expected_sha256: Optional[str] = None,
    progress: Optional[ProgressReporter] = None,
    _report_result: bool = True,
    _funcs_h_destination: Optional[pathlib.Path] = None,
) -> dict:
    """Verify a ROM, emit C into ``out_dir``, optionally sync ``funcs.h``.

    ``funcs.h`` is written from the cfg BEFORE the emit, into a pending file.
    The emitter reads the pending file for host aliases, so a
    fresh checkout's first regeneration equals every later one rather than
    differing by whatever an earlier run left on disk.
    ``_funcs_h_destination`` names where a staged ``funcs_h`` is published.
    """
    from tools import v2_emit, v2_sync_funcs_h

    reporter = progress or ProgressReporter()
    if region_paced and not instruction_blocks:
        raise ValueError("region-paced emission requires instruction-blocks")
    if aot_resume and not region_paced:
        raise ValueError("compiled resume requires region-paced emission")
    rom = pathlib.Path(rom).resolve()
    cfg_dir = pathlib.Path(cfg_dir).resolve()
    out_dir = pathlib.Path(out_dir).resolve()
    if funcs_h is not None:
        funcs_h = pathlib.Path(funcs_h).resolve()

    if not cfg_dir.is_dir():
        raise ValueError(f"cfg-dir is not a directory: {cfg_dir}")
    if not any(cfg_dir.glob("bank*.cfg")):
        raise ValueError(f"cfg-dir has no bank*.cfg files: {cfg_dir}")

    reporter.phase("verify", pct=0.05, message=f"Verifying ROM {rom.name}")
    identity = verify_rom(
        rom,
        expected_crc32=expected_crc32,
        expected_sha256=expected_sha256,
    )
    reporter.event(
        "rom",
        path=identity["path"],
        crc32=identity["crc32"],
        sha256=identity["sha256"],
        size=identity["size"],
        verified=identity.get("verified", False),
    )

    out_dir.mkdir(parents=True, exist_ok=True)
    emit_args = [
        "--rom", str(rom),
        "--cfg-dir", str(cfg_dir),
        "--out-dir", str(out_dir),
        "--analysis-backend", analysis_backend,
    ]
    if cfg_roots:
        emit_args.append("--cfg-roots")
    if instruction_blocks:
        emit_args.append("--instruction-blocks")
    if region_paced:
        emit_args.append("--region-paced")
    if aot_resume:
        emit_args.append("--aot-resume")
    if no_host_root_scan:
        emit_args.append("--no-host-root-scan")
    if image_overlays:
        emit_args.extend(["--image-original-sha256", identity["sha256"]])
    for overlay, expected in image_overlays or ():
        emit_args.extend(["--image-overlay", str(overlay), "--image-overlay-sha256", expected])
    for key, value in (emitter_options or {}).items():
        flag = "--" + key.replace("_", "-")
        if type(value) is bool:
            if value:
                emit_args.append(flag)
        else:
            emit_args.extend([flag, str(value)])
    for root in source_roots or ():
        emit_args.extend(["--source-root", str(pathlib.Path(root).resolve())])
    # Tier-2 coverage profile (the burn-down loop's promote step). Influences
    # only materialization: bailed observations are excluded, the LLE fallback
    # is never removed, and only hardware call landings or independently
    # declared function boundaries become roots. See
    # v2/program_emit.py:discover_profile_roots.
    for manifest in profile_manifests or ():
        emit_args.extend(
            ["--profile-manifest", str(pathlib.Path(manifest).resolve())])
    for manifest in historical_profile_manifests or ():
        emit_args.extend(
            ["--historical-profile-manifest", str(pathlib.Path(manifest).resolve())])
    if generation_recipe_digest:
        emit_args.extend(["--generation-recipe-digest", generation_recipe_digest])
    if legacy_profile_rom_sha256:
        emit_args.extend(["--legacy-profile-rom-sha256", legacy_profile_rom_sha256])

    def run_captured(tool, arguments: Sequence[str]) -> int:
        """Run a tools.* main(), keeping stdout JSONL-clean when needed."""
        if not reporter.json_progress:
            return run_tool(tool, arguments)
        capture = io.StringIO()
        with contextlib.redirect_stdout(capture):
            code = run_tool(tool, arguments)
        for line in capture.getvalue().splitlines():
            if line.strip():
                reporter.log(line)
        return code

    funcs_count = None
    with tempfile.TemporaryDirectory(prefix="snesrecomp-funcs-h-") as header_temp:
        pending_header = None
        if funcs_h is not None:
            # symbols.toml adds cfg functions; the emitter applies it first
            # thing, so do the same before deriving funcs.h from the cfg.
            # The emitter reports the synchronization; keep stdout clean here.
            from sync_symbols import sync_symbols
            with contextlib.redirect_stdout(io.StringIO()):
                sync_symbols(cfg_dir)
            pending_header = pathlib.Path(header_temp) / "funcs.h"
            sync_code = run_captured(
                v2_sync_funcs_h,
                ["--cfg-dir", str(cfg_dir), "--out", str(pending_header)],
            )
            if sync_code != 0:
                raise RuntimeError(f"funcs.h sync failed (exit {sync_code})")
            # Alias emission follows these declarations even when the header
            # lives in the build tree instead of the title's cfg directory.
            emit_args.extend(["--host-alias-header", str(pending_header)])

        reporter.phase(
            "emit",
            pct=0.15,
            message=f"Analyzing ROM and generating C into {out_dir}",
        )
        code = run_captured(v2_emit, emit_args)
        if code != 0:
            raise RuntimeError(f"source generation failed (exit {code})")

        if funcs_h is not None:
            reporter.phase(
                "sync_funcs_h",
                pct=0.9,
                message=f"Syncing function declarations to {funcs_h}",
            )
            text = pending_header.read_text(encoding="utf-8")
            funcs_h.parent.mkdir(parents=True, exist_ok=True)
            funcs_h.write_text(text, encoding="utf-8", newline="\n")
            reporter.log(f"funcs.h: wrote {funcs_h}")
            try:
                for line in text.splitlines():
                    if line.startswith("/* ") and " functions across all banks" in line:
                        funcs_count = int(line.split()[1])
                        break
            except ValueError:
                funcs_count = None

    result = {
        "ok": True,
        "rom": identity,
        "cfg_dir": str(cfg_dir),
        "out_dir": str(out_dir),
        "funcs_h": str(funcs_h) if funcs_h is not None else None,
        "funcs_count": funcs_count,
        "cfg_roots": bool(cfg_roots),
        "analysis_backend": analysis_backend,
        "instruction_blocks": bool(instruction_blocks),
        "region_paced": bool(region_paced),
        "aot_resume": bool(aot_resume),
    }
    if _report_result:
        reporter.phase("done", pct=1.0, message="Generate complete")
        reporter.result(**result)
    return result


def generate(**kwargs) -> dict:
    """Generate with the project's automatic recipe, including launcher calls.

    A failed hook leaves the published C and funcs.h unchanged. Hooks receive
    a new tree, so even in-place writers cannot mutate hard-linked live files.
    """
    from tools.generation_recipe import load_recipe

    cfg_dir = pathlib.Path(kwargs["cfg_dir"]).resolve()
    recipe = load_recipe(cfg_dir)
    if recipe is None:
        kwargs.pop("use_default_profiles", None)
        return _generate(**kwargs)
    ensure_tool_paths(pathlib.Path(__file__).resolve().parents[1])
    from v2.atomic_output import AtomicOutputDir
    options = dict(kwargs)
    use_default_profiles = options.pop("use_default_profiles", True)
    reporter = options.get("progress") or ProgressReporter()
    options["progress"] = reporter
    identity = recipe.identity()
    for key in ("expected_crc32", "expected_sha256"):
        declared, supplied = identity.get(key), options.get(key)
        if declared and supplied and declared.lower().removeprefix("0x") != supplied.lower().removeprefix("0x"):
            raise ValueError(f"{key} disagrees with recipe identity file")
        options[key] = supplied or declared or None
    rom = pathlib.Path(options["rom"]).resolve()
    verified = verify_rom(rom, expected_crc32=options.get("expected_crc32"),
                          expected_sha256=options.get("expected_sha256"))
    if recipe.data.get("bind_legacy_profiles"):
        if not options.get("expected_sha256"):
            raise ValueError("binding legacy profiles requires a verified expected SHA-256")
        supplied = options.get("legacy_profile_rom_sha256")
        if supplied and supplied.lower() != verified["sha256"].lower():
            raise ValueError("legacy profile binding differs from verified recipe ROM")
        options["legacy_profile_rom_sha256"] = verified["sha256"]
    for key in ("cfg_roots", "no_host_root_scan", "instruction_blocks", "region_paced", "aot_resume"):
        options[key] = bool(options.get(key) or recipe.data.get(key))
    options["emitter_options"] = dict(recipe.data.get("emitter", {}), **options.get("emitter_options", {}))
    options["image_overlays"] = [(recipe.local(p["file"]), p["sha256"])
                                 for p in recipe.data.get("image_overlays", [])]
    options["source_roots"] = list(dict.fromkeys(
        [*[recipe.local(p) for p in recipe.data.get("source_roots", [])],
         *(options.get("source_roots") or [])]))
    if options["region_paced"] and not options["instruction_blocks"]:
        raise ValueError("region-paced emission requires instruction-blocks")
    if options["aot_resume"] and not options["region_paced"]:
        raise ValueError("compiled resume requires region-paced emission")
    for key, recipe_key in (("profile_manifests", "profiles"),
                            ("historical_profile_manifests", "historical_profiles")):
        options[key] = list(dict.fromkeys(
            [*(recipe.profiles(recipe_key) if use_default_profiles else []), *(options.get(key) or [])]))
    options["generation_recipe_digest"] = hashlib.sha256(
        (recipe.digest() + "\0instruction_blocks=" + str(int(options["instruction_blocks"])) +
         "\0region_paced=" + str(int(options["region_paced"])) +
         # Only when on, so recipes without it keep their digest.
         ("\0aot_resume=1" if options["aot_resume"] else "")).encode("ascii")).hexdigest()
    target = pathlib.Path(options["out_dir"]).resolve()
    header = pathlib.Path(options["funcs_h"]).resolve() if options.get("funcs_h") else None
    if "generation_cfg_dir" in recipe.data:
        value = recipe.data["generation_cfg_dir"]
        cfg_dir = (pathlib.Path(str(target) + ".cfg") if value == "{out_dir}.cfg"
                   else recipe.local(value))
        options["cfg_dir"] = cfg_dir
    recipe.run("prepare", rom=rom, cfg_dir=cfg_dir, out_dir=target, reporter=reporter)
    transaction = AtomicOutputDir(target, seed_existing=False)
    try:
        with tempfile.TemporaryDirectory(prefix="snesrecomp-sdk-header-") as temp:
            staged_header = pathlib.Path(temp) / "funcs.h" if header else None
            options.update(out_dir=transaction.staging, funcs_h=staged_header,
                           _funcs_h_destination=header, _report_result=False)
            result = _generate(**options)
            recipe.run("postprocess", rom=rom, cfg_dir=cfg_dir,
                       out_dir=transaction.staging, reporter=reporter)
            from v2.source_graph import finalize_source_metadata
            image = rom.read_bytes()
            if len(image) % 1024 == 512:
                image = image[512:]
            if options["image_overlays"]:
                from tools.image_overlay import verified_overlay_image
                image, _ = verified_overlay_image(image, options["image_overlays"])
            finalize_source_metadata(transaction.staging, image)
            transaction.publish()
            if header:
                # Header may be on another volume; atomic_output writes its
                # replacement beside the destination before renaming it.
                from v2.atomic_output import write_if_changed
                write_if_changed(header, staged_header.read_text(encoding="utf-8"))
    finally:
        transaction.cleanup()
    result.update(out_dir=str(target), funcs_h=str(header) if header else None,
                  recipe=str(recipe.path))
    reporter.phase("done", pct=1.0, message="Generate complete")
    reporter.result(**result)
    return result


def verify_rom_command(args: argparse.Namespace, progress: ProgressReporter) -> int:
    try:
        identity = verify_rom(
            pathlib.Path(args.rom),
            expected_crc32=args.expected_crc32,
            expected_sha256=args.expected_sha256,
        )
    except RomVerifyError as exc:
        progress.error(str(exc), code=EXIT_VERIFY, details=exc.details)
        if progress.json_progress and exc.details:
            progress.event("verify_failed", **exc.details)
        elif not progress.json_progress and exc.details:
            print(f"details: {exc.details}", file=sys.stderr)
        return EXIT_VERIFY
    except (OSError, ValueError) as exc:
        progress.error(str(exc), code=EXIT_ERROR)
        return EXIT_ERROR

    progress.phase("done", pct=1.0, message="ROM verification succeeded")
    progress.result(ok=True, rom=identity)
    if not progress.json_progress:
        print(
            f"ok crc32={identity['crc32']} sha256={identity['sha256']} "
            f"size={identity['size']} path={identity['path']}"
        )
    return EXIT_OK


def generate_command(args: argparse.Namespace, progress: ProgressReporter) -> int:
    project_root = None
    if args.project_root:
        project_root = pathlib.Path(args.project_root).expanduser().resolve()
        if not project_root.is_dir():
            progress.error(
                f"project-root is not a directory: {project_root}",
                code=EXIT_USAGE,
            )
            return EXIT_USAGE

    try:
        generate(
            rom=_resolve_under(project_root, args.rom),
            cfg_dir=_resolve_under(project_root, args.cfg_dir),
            out_dir=_resolve_under(project_root, args.out_dir),
            funcs_h=(
                _resolve_under(project_root, args.funcs_h)
                if args.funcs_h else None
            ),
            cfg_roots=bool(args.cfg_roots),
            no_host_root_scan=bool(args.no_host_root_scan),
            source_roots=[
                _resolve_under(project_root, root) for root in args.source_root
            ],
            profile_manifests=[
                _resolve_under(project_root, m)
                for m in getattr(args, "profile_manifest", []) or []
            ],
            legacy_profile_rom_sha256=getattr(args, "legacy_profile_rom_sha256", None),
            analysis_backend=args.analysis_backend,
            instruction_blocks=bool(getattr(args, "instruction_blocks", False)),
            region_paced=bool(getattr(args, "region_paced", False)),
            aot_resume=bool(getattr(args, "aot_resume", False)),
            expected_crc32=args.expected_crc32,
            expected_sha256=args.expected_sha256,
            progress=progress,
            **({"emitter_options": {"native_coverage": pathlib.Path(
                args.native_coverage).expanduser().resolve()}}
               if getattr(args, "native_coverage", None) else {}),
        )
    except RomVerifyError as exc:
        progress.error(str(exc), code=EXIT_VERIFY, details=exc.details)
        if progress.json_progress and exc.details:
            progress.event("verify_failed", **exc.details)
        return EXIT_VERIFY
    except (OSError, RuntimeError, ValueError) as exc:
        progress.error(str(exc), code=EXIT_ERROR)
        return EXIT_ERROR
    return EXIT_OK


def add_identity_args(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--expected-crc32",
        help="optional CRC32 (8 hex digits, optional 0x prefix)",
    )
    parser.add_argument(
        "--expected-sha256",
        help="optional SHA-256 (64 hex digits)",
    )


def add_generate_parser(subparsers) -> None:
    generate_parser = subparsers.add_parser(
        "generate",
        help="regenerate C sources for an existing recomp project from a ROM",
    )
    generate_parser.add_argument("--rom", required=True, help="path to .sfc/.smc ROM")
    generate_parser.add_argument(
        "--cfg-dir",
        required=True,
        help="directory containing bank*.cfg analysis seeds",
    )
    generate_parser.add_argument(
        "--out-dir",
        required=True,
        help="directory for generated C (created if missing)",
    )
    generate_parser.add_argument(
        "--project-root",
        help="resolve relative --rom/--cfg-dir/--out-dir/--funcs-h paths here",
    )
    generate_parser.add_argument(
        "--funcs-h",
        help="optional path to rewrite with v2_sync_funcs_h.py",
    )
    generate_parser.add_argument(
        "--cfg-roots",
        action="store_true",
        help="seed analysis from every cfg func declaration",
    )
    generate_parser.add_argument(
        "--no-host-root-scan",
        action="store_true",
        help="do not scan host sources for additional AOT roots",
    )
    generate_parser.add_argument(
        "--source-root",
        action="append",
        default=[],
        help="extra host source root for root discovery (repeatable)",
    )
    generate_parser.add_argument(
        "--profile-manifest",
        action="append",
        default=[],
        help="tier-2 coverage manifest to seed optional AOT roots from "
             "(repeatable); clean call landings only, bails excluded",
    )
    generate_parser.add_argument(
        "--legacy-profile-rom-sha256",
        help="explicitly associate an unbound v1 profile with this ROM SHA-256",
    )
    generate_parser.add_argument(
        "--analysis-backend",
        choices=("auto", "native", "python"),
        default="native",
        help="accepted for compatibility: the native analyzer is the only "
             "one (auto means native; python is an error)",
    )
    add_identity_args(generate_parser)
    generate_parser.add_argument("--region-paced", action="store_true",
                                 help="opt in to conservative per-access region timing (requires --instruction-blocks)")
    generate_parser.add_argument("--aot-resume", action="store_true",
                                 help="every compiled instruction is also an entry, so code a deadline stopped in "
                                      "goes on compiled (requires --region-paced)")
    generate_parser.add_argument("--instruction-blocks", action="store_true",
                                 help="check host deadlines at every guest instruction boundary")
    generate_parser.add_argument("--native-coverage", metavar="PATH",
                                 help="also write the analyzer's per-variant decoded instructions "
                                      "to PATH for tools/gap_bracket.py (docs/GAP_BRACKET.md)")
    generate_parser.add_argument(
        "--json-progress",
        action="store_true",
        help="emit JSONL progress/result events on stdout",
    )
    generate_parser.set_defaults(handler=generate_command)


def add_verify_parser(subparsers) -> None:
    verify_parser = subparsers.add_parser(
        "verify-rom",
        help="check ROM shape and optional expected digests",
    )
    verify_parser.add_argument("--rom", required=True, help="path to .sfc/.smc ROM")
    add_identity_args(verify_parser)
    verify_parser.add_argument(
        "--json-progress",
        action="store_true",
        help="emit JSONL progress/result events on stdout",
    )
    verify_parser.set_defaults(handler=verify_rom_command)


def ensure_tool_paths(root: pathlib.Path) -> None:
    os.environ.setdefault("SNESRECOMP_ROOT", str(root))
    for path in (root, root / "recompiler", root / "tools"):
        value = str(path)
        if value not in sys.path:
            sys.path.insert(0, value)
