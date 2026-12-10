"""End-to-end checks for the new-project scaffolder.

Runs tools/new_project/setup_project.sh against a synthetic, redistributable
SNES image — the same fixture idea tools/smoke_cli_package.py uses, so no real
ROM is needed and nothing copyrighted enters the test tree.

Runs with --no-submodules, so it needs no network and no toolchain and stays
cheap. What it pins is the part that silently rots — the layout, the token
substitution, and the promises the generated files make. Cloning and building
are exercised by hand against a real framework checkout.
"""

from __future__ import annotations

import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

import pytest

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
SETUP = REPO_ROOT / "tools" / "new_project" / "setup_project.sh"
PROBE = REPO_ROOT / "tools" / "new_project" / "probe_rom.py"


@pytest.fixture(autouse=True)
def _use_test_interpreter(monkeypatch):
    # Shell subprocesses must use the same installed Python as pytest, not
    # Windows' python3 Store alias or an unrelated MSYS installation.
    monkeypatch.setenv("PYTHON", pathlib.Path(sys.executable).as_posix())
    # Most fixtures deliberately have no framework submodule. A caller's
    # checkout override would let them generate anyway and mask that case.
    # Tests that need a framework pass their own explicit override.
    monkeypatch.delenv("SNESRECOMP_ROOT", raising=False)


def _fixture_rom(path: pathlib.Path) -> None:
    """A 32 KiB LoROM image with a well-formed cartridge header.

    Synthetic and redistributable: 0x60 (RTS) at the reset target, vectors
    pointing at it, and a header whose checksum/complement agree so the probe
    exercises its valid-image path rather than its warning path.
    """
    rom = bytearray([0xFF] * 0x8000)
    rom[0] = 0x60                              # RTS at $00:8000
    base = 0x7FC0
    title = b"FIXTURE QUEST        "           # exactly 21 bytes
    rom[base:base + 21] = title
    rom[base + 0x15] = 0x20                    # LoROM, slow
    rom[base + 0x16] = 0x00                    # ROM only, no coprocessor
    rom[base + 0x17] = 0x05                    # 32 KiB
    rom[base + 0x18] = 0x00                    # no SRAM
    rom[base + 0x19] = 0x01                    # North America
    rom[base + 0x1C:base + 0x1E] = b"\xFF\xFF"  # complement
    rom[base + 0x1E:base + 0x20] = b"\x00\x00"  # checksum
    for offset in (0x0A, 0x0E, 0x1C):          # NMI / IRQ / RESET
        rom[0x7FE0 + offset:0x7FE0 + offset + 2] = bytes([0x00, 0x80])
    path.write_bytes(bytes(rom))


def _scaffold(tmp: pathlib.Path, *extra: str) -> pathlib.Path:
    rom = tmp / "fixture.sfc"
    _fixture_rom(rom)
    result = subprocess.run(
        ["sh", str(SETUP), "--rom", str(rom), "--dir", str(tmp),
         "--name", "Fixture Quest", "--yes", "--no-submodules", *extra],
        cwd=REPO_ROOT, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    assert result.returncode == 0, f"scaffold failed:\n{result.stdout}"
    project = tmp / "FixtureQuestSNESRecomp"
    assert project.is_dir(), f"scaffold produced no project:\n{result.stdout}"
    return project


def test_probe_reads_the_cartridge_header():
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        rom = tmp / "fixture.sfc"
        _fixture_rom(rom)
        out = tmp / "probe.json"
        subprocess.run(
            [sys.executable, str(PROBE), str(rom), "--json-out", str(out), "--quiet"],
            check=True, cwd=REPO_ROOT)
        info = json.loads(out.read_text())

        assert info["mapping"] == "lorom", info["mapping"]
        assert info["region"] == "USA", info["region"]
        assert info["coprocessor"] == "none", info["coprocessor"]
        assert info["header_title"] == "FIXTURE QUEST", info["header_title"]
        assert info["reset_vector"] == "8000", info["reset_vector"]
        assert info["checksum_valid"] is True
        assert info["project_name"] == "FixtureQuestSNESRecomp", info["project_name"]
        assert len(info["sha256"]) == 64


def test_probe_flags_an_unverifiable_header():
    """A bad checksum has to be reported, not silently accepted: it usually
    means an over-dump or a patched image, and generating from one produces
    confusing divergence much later."""
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        rom = tmp / "fixture.sfc"
        _fixture_rom(rom)
        raw = bytearray(rom.read_bytes())
        raw[0x7FC0 + 0x1E] = 0x12          # break checksum/complement agreement
        rom.write_bytes(bytes(raw))
        out = tmp / "probe.json"
        subprocess.run(
            [sys.executable, str(PROBE), str(rom), "--json-out", str(out), "--quiet"],
            check=True, cwd=REPO_ROOT)
        assert json.loads(out.read_text())["checksum_valid"] is False


def test_scaffold_writes_the_expected_layout():
    with tempfile.TemporaryDirectory() as directory:
        project = _scaffold(pathlib.Path(directory))
        expected = [
            "CMakeLists.txt", "VERSION", ".gitignore", "README.md", "AGENTS.md", ".recomp.json",
            "recomp/bank00.cfg", "recomp/symbols.toml", "recomp/README.md", "recomp/generate.toml",
            "src/main.c", "src/game_rtl.c", "src/game_rtl.h",
            "src/host_contract.c", "src/variables.h", "src/gen_stubs.c",
            "rom_identity.txt", "mods/preloaded/README.md",
            "tools/regen.sh", "scripts/package_release.sh",
        ]
        missing = [name for name in expected if not (project / name).is_file()]
        assert not missing, f"scaffold omitted: {missing}"
        for script in ("tools/regen.sh", "scripts/package_release.sh"):
            mode = (project / script).stat().st_mode
            if os.name != "nt":  # Windows stat does not expose POSIX chmod bits.
                assert mode & 0o111, f"{script} is not executable"


def test_scaffold_points_agents_at_the_gate_guide():
    """Agents working in a port read the port's AGENTS.md, not the
    framework's, so the gate advice has to be there. Every framework path it
    names must exist, and --unpaced must still be a flag the host parses."""
    with tempfile.TemporaryDirectory() as directory:
        project = _scaffold(pathlib.Path(directory))
        agents = (project / "AGENTS.md").read_text(encoding="utf-8")
    assert "snesrecomp/docs/HEADLESS_GATES.md" in agents
    assert "--unpaced" in agents
    host_args = (REPO_ROOT / "runner" / "src" / "host_args.c").read_text(encoding="utf-8")
    assert '"--unpaced"' in host_args, "AGENTS.md names a flag the host no longer parses"
    named = set(re.findall(r"snesrecomp/([\w./-]+\.md)", agents))
    assert named, "AGENTS.md links no framework docs"
    missing = sorted(p for p in named if not (REPO_ROOT / p).is_file())
    assert not missing, f"AGENTS.md links framework docs that do not exist: {missing}"


def test_scaffold_leaves_no_unfilled_tokens():
    """An unsubstituted @TOKEN@ in a CMakeLists or a shell script fails much
    later and much more confusingly than it would here."""
    with tempfile.TemporaryDirectory() as directory:
        project = _scaffold(pathlib.Path(directory))
        offenders = []
        for path in project.rglob("*"):
            if not path.is_file() or ".git" in path.parts or "snesrecomp" in path.parts:
                continue
            try:
                text = path.read_text(encoding="utf-8")
            except (UnicodeDecodeError, OSError):
                continue
            if "@" in text:
                import re
                for match in re.findall(r"@[A-Z0-9_]+@", text):
                    offenders.append(f"{path.relative_to(project)}: {match}")
        assert not offenders, f"unfilled tokens: {offenders}"


def test_scaffold_carries_rom_identity_into_the_pipeline():
    """rom_identity.txt is the one place the digests live, and every consumer
    must reach them from there — that is what stops a mismatched revision
    generating quietly wrong output."""
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        project = _scaffold(tmp)
        import hashlib
        import zlib
        raw = (tmp / "fixture.sfc").read_bytes()
        crc = "%08x" % (zlib.crc32(raw) & 0xFFFFFFFF)
        sha = hashlib.sha256(raw).hexdigest()

        identity = (project / "rom_identity.txt").read_text(encoding="utf-8")
        assert crc in identity, "rom_identity.txt is missing the ROM CRC32"
        # The launcher's path cache is seeded with the dump the project was
        # set up from, so the first launch does not ask for a ROM.
        cache = (project / "rom.cfg").read_text(encoding="utf-8").strip()
        assert pathlib.Path(cache).resolve() == (tmp / "fixture.sfc").resolve(), cache
        assert sha in identity, "rom_identity.txt is missing the ROM SHA-256"
        # The catalog matches on every digest; a submission takes them from
        # here instead of hashing the ROM again, so all of them are recorded.
        assert hashlib.md5(raw).hexdigest() in identity, "rom_identity.txt is missing the MD5"
        assert hashlib.sha1(raw).hexdigest() in identity, "rom_identity.txt is missing the SHA-1"
        assert f"rom_size        = {len(raw)}" in identity, "rom_identity.txt is missing rom_size"

        # The README is documentation and still states them for a reader.
        readme = (project / "README.md").read_text(encoding="utf-8")
        assert crc in readme and sha in readme, "README lost the digests"


def test_digests_are_not_copied_into_code_or_scripts():
    """The point of rom_identity.txt: no consumer may carry its own copy of a
    digest, because a second copy is a second thing to forget on a revision
    bump. regen.sh must PARSE the file, and the build must GENERATE from it."""
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        project = _scaffold(tmp)
        import hashlib
        import zlib
        raw = (tmp / "fixture.sfc").read_bytes()
        crc = "%08x" % (zlib.crc32(raw) & 0xFFFFFFFF)
        sha = hashlib.sha256(raw).hexdigest()

        for name in ("tools/regen.sh", "src/main.c", "CMakeLists.txt",
                     "scripts/package_release.sh",
                     ".github/workflows/release.yml"):
            text = (project / name).read_text(encoding="utf-8")
            assert crc not in text, f"{name} hardcodes the CRC32"
            assert sha not in text, f"{name} hardcodes the SHA-256"

        regen = (project / "tools/regen.sh").read_text(encoding="utf-8")
        assert "rom_identity.txt" in regen, "regen.sh does not read the identity"
        assert "regen_project.sh" in regen
        assert 'identity_file = "rom_identity.txt"' in (project / "recomp/generate.toml").read_text()
        cmake = (project / "CMakeLists.txt").read_text(encoding="utf-8")
        assert "snesrecomp_rom_identity" in cmake, "build does not generate it"


def test_scaffold_never_stages_the_rom():
    """Licensing is not a matter of remembering: the ROM must not be copied
    in, and .gitignore must block it if someone does."""
    with tempfile.TemporaryDirectory() as directory:
        project = _scaffold(pathlib.Path(directory))
        roms = [p for p in project.rglob("*")
                if p.suffix.lower() in (".sfc", ".smc")]
        assert not roms, f"scaffold copied ROM data: {roms}"
        ignore = (project / ".gitignore").read_text(encoding="utf-8")
        for pattern in ("*.sfc", "*.smc", "/src/gen/"):
            assert pattern in ignore, f".gitignore is missing {pattern}"


def test_multitap_options_reach_the_build():
    """--players above two has to configure a tap, or the extra seats are
    unreachable and the project quietly builds a two-player game."""
    with tempfile.TemporaryDirectory() as directory:
        project = _scaffold(pathlib.Path(directory), "--players", "5")
        cmake = (project / "CMakeLists.txt").read_text(encoding="utf-8")
        assert "SNES_MULTITAP=port2" in cmake, cmake[-400:]
        readme = (project / "README.md").read_text(encoding="utf-8")
        assert "Up to 5 players" in readme

    with tempfile.TemporaryDirectory() as directory:
        project = _scaffold(pathlib.Path(directory), "--players", "8")
        cmake = (project / "CMakeLists.txt").read_text(encoding="utf-8")
        assert "SNES_MULTITAP=both" in cmake, cmake[-400:]


def test_rollback_option_reaches_the_build():
    """Rollback is part of netplay, not a second option: --rollback scaffolds
    a netplay project, and the framework's snesrecomp_enable_recomp_net()
    links retcomm-rbengine for it -- no per-project CMake line."""
    with tempfile.TemporaryDirectory() as directory:
        project = _scaffold(pathlib.Path(directory), "--rollback")
        cmake = (project / "CMakeLists.txt").read_text(encoding="utf-8")
        assert "snesrecomp_enable_recomp_net" in cmake
        assert "snesrecomp_enable_rollback" not in cmake, "rollback is the framework's call"
    net_cmake = (REPO_ROOT / "runner" / "recomp_net.cmake").read_text(encoding="utf-8")
    body = net_cmake[net_cmake.index("function(snesrecomp_enable_recomp_net"):]
    body = body[:body.index("endfunction()")]
    assert "snesrecomp_enable_rollback(${target})" in body, \
        "snesrecomp_enable_recomp_net must link the rollback engine"

    with tempfile.TemporaryDirectory() as directory:
        project = _scaffold(pathlib.Path(directory))
        cmake = (project / "CMakeLists.txt").read_text(encoding="utf-8")
        assert "snesrecomp_enable_rollback" not in cmake
        assert "Netplay is not built" in cmake


def test_unreachable_framework_remote_creates_nothing():
    """The failure that motivated the preflight: a framework URL that resolves
    to nothing used to fail half way through `git submodule add` and leave a
    partial project directory behind, which the next run then refused to
    overwrite. Check before creating, and create nothing on failure."""
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        rom = tmp / "fixture.sfc"
        _fixture_rom(rom)
        result = subprocess.run(
            ["sh", str(SETUP), "--rom", str(rom), "--dir", str(tmp),
             "--name", "Fixture Quest", "--yes", "--snesrecomp-url",
             "https://github.invalid/does-not/exist.git"],
            cwd=REPO_ROOT, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        assert result.returncode != 0, result.stdout
        assert "cannot reach" in result.stdout, result.stdout
        assert "Nothing has been created" in result.stdout, result.stdout
        assert not (tmp / "FixtureQuestSNESRecomp").exists(), \
            "a partial project was left behind"


def test_framework_url_defaults_to_this_checkout():
    """The URL is read from the checkout's own origin rather than hard-coded,
    so it cannot drift from where snesrecomp actually lives."""
    text = SETUP.read_text(encoding="utf-8")
    assert "remote get-url origin" in text
    assert "TechnicallyComputers/snesrecomp" not in text, \
        "the framework URL is hard-coded to the wrong org again"


def test_framework_capability_gaps_are_checked_not_discovered():
    """Reachable is not capable. A framework ref pinned before a feature
    exists cannot provide it, and the scaffolder has to say so in its own
    words rather than letting regen.sh fail later with an argparse error that
    names nothing useful."""
    text = SETUP.read_text(encoding="utf-8")
    # generate, netplay and rollback each get checked against the pinned ref
    assert "snesrecomp_cli.py generate --help" in text
    assert "lib/retcomm-rbengine/CMakeLists.txt" in text
    assert "lib/recomp-net/CMakeLists.txt" in text
    # a gap disables the doomed step instead of running it
    assert "DO_GENERATE=0" in text
    # and the closing hints must not hand back a command that just failed
    assert "fix that first, then:" in text


def test_generate_without_submodules_says_what_to_do():
    """--no-submodules leaves no framework, so generating is impossible. The
    message has to name the fix, not just fail."""
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        rom = tmp / "fixture.sfc"
        _fixture_rom(rom)
        result = subprocess.run(
            ["sh", str(SETUP), "--rom", str(rom), "--dir", str(tmp),
             "--name", "Fixture Quest", "--yes", "--no-submodules",
             "--generate"],
            cwd=REPO_ROOT, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        assert result.returncode == 0, result.stdout
        assert "submodule update --init" in result.stdout, result.stdout


def test_github_creation_is_opt_in():
    """Nothing assumes a GitHub repo. Without --create-github there must be no
    remote, no push, and no gh call — just a complete local repository."""
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        project = _scaffold(tmp)
        remotes = subprocess.run(
            ["git", "-C", str(project), "remote"],
            text=True, stdout=subprocess.PIPE).stdout.strip()
        assert remotes == "", f"unexpected remote: {remotes!r}"
        log = subprocess.run(
            ["git", "-C", str(project), "log", "--oneline"],
            text=True, stdout=subprocess.PIPE).stdout
        assert "scaffold" in log, log


def test_framework_ref_defaults_to_this_checkouts_branch():
    """A scaffold cut from a checkout has to pin the framework that checkout
    actually has. Hard-coding "main" silently produced projects that could
    not generate or build whenever the work lived on a branch — which is the
    normal state while a feature is in progress."""
    text = SETUP.read_text(encoding="utf-8")
    assert "symbolic-ref --quiet --short HEAD" in text
    # and a branch the remote does not have must still yield a working tree
    assert "FRAMEWORK_REF_UNPUSHED" in text
    # The local commit has to be staged before `submodule update` runs, or it
    # is snapped back to whatever `submodule add` recorded. Anchor on the
    # submodule section: the flag documentation in the header mentions the
    # same command and would otherwise match first.
    section = text[text.index('echo "== Adding submodules =="'):]
    add_at = section.index("git add snesrecomp")
    update_at = section.index("git submodule update --init --recursive")
    assert add_at < update_at, \
        "the gitlink must be staged before submodule update restores it"


def test_ci_workflow_is_manual_only():
    """A run is a release decision made by a person on the Actions page.
    Releases across the port set are driven from the studio bulk tool, and a
    workflow that also fires on every push competes with it: wasted minutes,
    and an ambiguous answer to "did CI pass" when the two disagree."""
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        project = _scaffold(tmp, "--ci")
        workflow = project / ".github" / "workflows" / "release.yml"
        assert workflow.is_file(), "CI was requested but no workflow was written"
        text = workflow.read_text(encoding="utf-8")

        body = text[text.index("\non:"):text.index("\njobs:")]
        assert "workflow_dispatch" in body, body
        for trigger in ("push:", "pull_request:", "schedule:"):
            assert trigger not in body, f"{trigger} must not trigger this workflow"

        # Publishing is the default and a checkbox, not a tag ceremony: the
        # workflow chooses the next version and tags the commit itself.
        publish = body[body.index("publish_release:"):]
        publish = publish[:publish.index("\n      version:")]
        assert "default: true" in publish, publish
        assert "version:" in body and "bump:" in body
        assert "git tag -a" in text and "git push origin \"refs/tags/" in text
        assert "make_latest: true" in text


def test_host_template_builds_against_both_sdl_backends():
    """The scaffolded host must compile under SDL2 and SDL3.

    sdl_compat.h defines SDL_ENABLE_OLD_NAMES for SDL3, so the SDL2 spellings
    work on both; the SDL3-only names do not. This shipped broken because the
    development machine had SDL3 and nothing compiled it against SDL2 until
    the generated CI did.
    """
    import re
    template = (REPO_ROOT / "tools" / "new_project" / "templates"
                / "main.c.in").read_text(encoding="utf-8")
    # Scan code only: the comment explaining this rule names the very
    # identifiers it forbids.
    code = re.sub(r"/\*.*?\*/", " ", template, flags=re.S)
    code = re.sub(r"//[^\n]*", " ", code)
    sdl3_only = [name for name in ("SDL_EVENT_QUIT", "SDL_EVENT_KEY_DOWN",
                                   "SDL_EVENT_KEY_UP")
                 if name in code]
    assert not sdl3_only, f"SDL3-only names in the host template: {sdl3_only}"


def test_scaffold_refuses_to_overwrite():
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        _scaffold(tmp)
        rom = tmp / "fixture.sfc"
        result = subprocess.run(
            ["sh", str(SETUP), "--rom", str(rom), "--dir", str(tmp),
             "--name", "Fixture Quest", "--yes", "--no-submodules"],
            cwd=REPO_ROOT, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        assert result.returncode != 0, "second run should refuse"
        assert "already exists" in result.stdout, result.stdout


def test_a_bare_argument_is_the_rom():
    """`setup_project.sh game.sfc` -- the ROM is the one thing a new project
    is cut from, so it does not need a flag."""
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        rom = tmp / "fixture.sfc"
        _fixture_rom(rom)
        result = subprocess.run(
            ["sh", str(SETUP), str(rom), "--dir", str(tmp),
             "--name", "Fixture Quest", "--yes", "--no-submodules"],
            cwd=REPO_ROOT, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        assert result.returncode == 0, result.stdout
        assert (tmp / "FixtureQuestSNESRecomp" / "rom_identity.txt").is_file()


def test_no_rom_is_an_error_when_nobody_can_be_asked():
    with tempfile.TemporaryDirectory() as directory:
        result = subprocess.run(
            ["sh", str(SETUP), "--dir", directory, "--yes", "--no-submodules"],
            cwd=REPO_ROOT, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        assert result.returncode != 0
        assert "--rom" in result.stdout, result.stdout
        assert not any(pathlib.Path(directory).iterdir()), "created something"


def test_non_interactive_runs_do_not_reach_the_network():
    """Boxart is a download. A --yes run (scripts, CI, this suite) must not
    start one because a default said so; it is asked on a terminal and
    otherwise needs --fetch-boxart."""
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        rom = tmp / "fixture.sfc"
        _fixture_rom(rom)
        result = subprocess.run(
            ["sh", str(SETUP), "--rom", str(rom), "--dir", str(tmp),
             "--name", "Fixture Quest", "--yes", "--no-submodules"],
            cwd=REPO_ROOT, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        assert result.returncode == 0, result.stdout
        assert "Fetching boxart" not in result.stdout, result.stdout
        project = tmp / "FixtureQuestSNESRecomp"
        assert not (project / "launcher_assets" / "img" / "boxart.tga").exists()


def _drive_on_a_pty(cmd, answer, timeout=120):
    """Run cmd on a pseudo-terminal, answering each prompt through answer().
    setup_project.sh reads /dev/tty, so a pipe cannot exercise its questions;
    this is the only way to test the flow a person actually sees."""
    import os
    import pty
    import select
    import time

    pid, fd = pty.fork()
    if pid == 0:  # child
        os.execvp(cmd[0], cmd)
    out = b""
    pending = b""
    last = time.time()
    while True:
        ready, _, _ = select.select([fd], [], [], 0.5)
        if ready:
            try:
                chunk = os.read(fd, 4096)
            except OSError:
                break
            if not chunk:
                break
            out += chunk
            pending += chunk
            last = time.time()
            if pending.endswith(b": "):
                prompt = pending.decode(errors="replace").splitlines()[-1]
                os.write(fd, answer(prompt).encode() + b"\n")
                pending = b""
        elif time.time() - last > timeout:
            os.kill(pid, 9)
            break
    _, status = os.waitpid(pid, 0)
    return os.waitstatus_to_exitcode(status), out.decode(errors="replace")


@pytest.mark.skipif(not hasattr(__import__("os"), "fork"), reason="needs fork/pty")
def test_the_interactive_flow_asks_and_listens():
    """No flags at all: the ROM is the first question, every setting after it
    is asked with a probed default, and the answers reach the project."""
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        rom = tmp / "fixture.sfc"
        _fixture_rom(rom)

        asked = []

        def answer(prompt):
            asked.append(prompt)
            p = prompt.lower()
            if "path to the rom" in p:
                return str(rom)
            if "max players" in p:
                return "3"
            if "short description" in p:
                return "Driven through a pty"
            if "boxart" in p or "netplay" in p or "generate c" in p:
                return "n"
            return ""   # take the default

        code, out = _drive_on_a_pty(
            ["sh", str(SETUP), "--dir", str(tmp), "--no-submodules"], answer)
        assert code == 0, out

        text = " | ".join(asked)
        for question in ("Path to the ROM", "Max players",
                         "Multitap", "boxart and metadata", "netplay", "GitHub Actions",
                         "Generate C", "gh?", "Proceed?"):
            assert question in text, f"never asked {question!r}:\n{out}"
        # The title is NOT asked: the probe names the project (header, then
        # filename) the way Studio does, and says so.
        assert "Display name" not in text, f"asked for a title the probe supplied:\n{out}"
        assert "title: Fixture Quest (from the ROM" in out, out

        project = tmp / "FixtureQuestSNESRecomp"
        assert project.is_dir(), out
        readme = (project / "README.md").read_text(encoding="utf-8")
        assert "Driven through a pty" in readme
        cmake = (project / "CMakeLists.txt").read_text(encoding="utf-8")
        assert "Seats: 3" in cmake and "port2" in cmake, cmake
        assert not (project / "launcher_assets" / "img" / "boxart.tga").exists()


def test_mods_are_built_into_every_project():
    """Mod support is not a scaffold option. A build without it cannot send
    or receive mods (the lobby says so on every init), so the loader, the
    launcher's Mods page, the staged catalog, the runtime wiring in main.c,
    the packaged mods/ directory and the netplay gate all come standard."""
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        project = _scaffold(tmp, "--rollback")

        cmake = (project / "CMakeLists.txt").read_text(encoding="utf-8")
        assert "set(SNESRECOMP_ENABLE_MODS ON" in cmake, "loader not enabled"
        assert cmake.index("SNESRECOMP_ENABLE_MODS ON") < cmake.index(
            "runner/runner.cmake)"), "must be set before runner.cmake reads it"
        assert "snesrecomp_target_mod_catalog(FixtureQuestSNESRecomp " \
               "${CMAKE_SOURCE_DIR}/mods/preloaded)" in cmake, "catalog not staged"
        assert cmake.count("snesrecomp_codegen_host.c") == 1, \
            "codegen host wired more than once"

        # The runtime wiring lives in the framework's desktop host, which the
        # scaffold links (snesrecomp_target_desktop_host); main.c is the shim
        # that hands it the identity, game_id included.
        assert "snesrecomp_target_desktop_host(FixtureQuestSNESRecomp" in cmake, \
            "framework host not linked"
        host_c = (REPO_ROOT / "runner" / "src" / "desktop" / "host_main.c").read_text(
            encoding="utf-8")
        for call in ("snes_mod_runtime_initialize_c", "snes_mod_runtime_commit_c",
                     "snes_mod_runtime_activate_plugins_c",
                     "snes_mod_runtime_launcher_provider_c",
                     "snes_netplay_rb_set_modset"):
            assert call in host_c, f"the framework host does not call {call}"
        main_c = (project / "src" / "main.c").read_text(encoding="utf-8")
        assert "SNESRECOMP_ROM_GAME_ID" in main_c, "game id not compiled in"
        assert "snesrecomp_desktop_main(" in main_c, "main.c is not the host shim"

        identity = (project / "rom_identity.txt").read_text(encoding="utf-8")
        assert "game_id         = fixturequest-usa" in identity, identity

        assert (project / "mods" / "preloaded" / "packages" / ".gitkeep").is_file()
        readme = (project / "mods" / "preloaded" / "README.md").read_text(
            encoding="utf-8")
        assert 'game_id = "fixturequest-usa"' in readme

        package = (project / "scripts" / "package_release.sh").read_text(
            encoding="utf-8")
        assert "--runtime-dir mods" in package, "release zip would omit mods/"


def test_recomp_ui_ref_is_declared_by_the_framework():
    """The framework's lobby client compiles against recomp-ui's header, so
    the framework -- not the scaffolder -- says which recomp-ui ref a new
    project pins. Hard-coding "master" here produced netplay projects that
    could not compile snes_host_lobby.c."""
    declared = (REPO_ROOT / "tools" / "new_project" / "RECOMP_UI_REF").read_text(
        encoding="utf-8").strip()
    assert declared, "tools/new_project/RECOMP_UI_REF is empty"
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        rom = tmp / "fixture.sfc"
        _fixture_rom(rom)
        result = subprocess.run(
            ["sh", str(SETUP), "--rom", str(rom), "--dir", str(tmp),
             "--name", "Fixture Quest", "--yes", "--no-submodules"],
            cwd=REPO_ROOT, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        assert result.returncode == 0, result.stdout
        assert f"recomp-ui:  {declared}" in result.stdout, result.stdout


def _live_cmake(text: str) -> str:
    return "\n".join(line for line in text.splitlines()
                     if not line.lstrip().startswith("#"))


def test_a_no_recomp_ui_scaffold_leaves_the_launcher_out():
    """--no-recomp-ui is the build an external launcher starts with
    command-line arguments. Its CMakeLists must not reach for recomp-ui at
    all: no RECOMP_UI_ROOT, no recomp_ui.cmake, and no codegen host, whose
    header speaks recomp-ui's types. The default scaffold is the control."""
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        (tmp / "ui").mkdir()
        (tmp / "no-ui").mkdir()
        default = _live_cmake((_scaffold(tmp / "ui") / "CMakeLists.txt")
                              .read_text(encoding="utf-8"))
        assert "include(${RECOMP_UI_ROOT}/recomp_ui.cmake)" in default
        project = _scaffold(tmp / "no-ui", "--no-recomp-ui")
        cmake = _live_cmake((project / "CMakeLists.txt").read_text(encoding="utf-8"))
        for needle in ("RECOMP_UI_ROOT", "recomp_ui.cmake",
                       "recomp_target_launcher_ui", "snesrecomp_codegen_host.c"):
            assert needle not in cmake, f"--no-recomp-ui scaffold still wires {needle}"
        assert "snesrecomp_target_desktop_host(FixtureQuestSNESRecomp" in cmake
        gitmodules = project / ".gitmodules"
        assert not gitmodules.exists() or "recomp-ui" not in gitmodules.read_text(
            encoding="utf-8")


def _recomp_ui_leaks(source: str) -> list[str]:
    """Lines of C that name recomp-ui outside a RECOMP_LAUNCHER guard.

    In C a typedef name needs its header; only `struct RecompLauncherC...`
    (an opaque pointer) compiles without it. Tracks #if nesting well enough
    for the host's guards: `#if defined(RECOMP_LAUNCHER)`, `#ifdef`, the
    negated forms and their `#else` branches.
    """
    import re
    source = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"),
                    source, flags=re.S)
    source = re.sub(r"//[^\n]*", "", source)
    source = re.sub(r'"(?:\\.|[^"\\\n])*"', '""', source)
    names = re.compile(r"(?<!struct )\bRecompLauncherC\w+|\bRECOMP_LAUNCHER_\w+"
                       r"|\brecomp_launcher_\w+\s*\(")
    guard = re.compile(r"RECOMP_LAUNCHER|SNES_HOST_HAS_RECOMP_UI")
    negated = re.compile(r"\s*!\s*defined")
    stack, leaks = [], []
    for number, line in enumerate(source.splitlines(), 1):
        directive = re.match(r"\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)", line)
        if directive:
            kind, cond = directive.groups()
            if kind in ("if", "ifdef", "ifndef", "elif"):
                frame = [bool(guard.search(cond)),
                         kind == "ifndef" or bool(negated.match(cond)), False]
                if kind == "elif" and stack:
                    stack[-1] = frame
                elif kind != "elif":
                    stack.append(frame)
            elif kind == "else" and stack:
                stack[-1][2] = True
            elif kind == "endif" and stack:
                stack.pop()
            continue
        guarded = any(ui and neg == in_else for ui, neg, in_else in stack)
        if not guarded and names.search(line):
            leaks.append(f"{number}: {line.strip()}")
    return leaks


def test_the_desktop_host_compiles_without_recomp_ui():
    """A --no-recomp-ui port compiles the shared desktop host with no
    recomp-ui on the include path. A required-mod check that walked
    recomp-ui's Mods provider outside the guard broke every such port at
    host_main.c ("must use 'struct' tag to refer to type
    'RecompLauncherCModProvider'"). No toolchain is needed to see it."""
    sources = sorted((REPO_ROOT / "runner" / "src" / "desktop").glob("*.c"))
    sources += sorted((REPO_ROOT / "runner" / "src").glob("*.c"))
    assert any(p.name == "host_main.c" for p in sources)
    # The scanner must still recognise the original leak.
    assert _recomp_ui_leaks(
        "static void f(void) {\n"
        "  const RecompLauncherCModProvider *p = 0;\n"
        "#if defined(RECOMP_LAUNCHER)\n"
        "  RecompLauncherCModFeature ok;\n"
        "#else\n"
        "  RecompLauncherCModFeature bad;\n"
        "#endif\n"
        "}\n") == ["2: const RecompLauncherCModProvider *p = 0;",
                   "6: RecompLauncherCModFeature bad;"]
    found = {p.relative_to(REPO_ROOT).as_posix(): leaks
             for p in sources
             if (leaks := _recomp_ui_leaks(p.read_text(encoding="utf-8",
                                                       errors="replace")))}
    assert not found, ("recomp-ui names used outside a RECOMP_LAUNCHER "
                       f"guard: {found}")


def test_the_repo_root_never_reaches_the_include_path():
    """A scaffolded port ships VERSION at its root.

    On Windows -- and on macOS, whose filesystem is case-insensitive by
    default -- an -I of that root makes libc++'s `#include <version>` read
    VERSION instead, and the build dies with a parse error inside <cmath>
    pointing at a line that says "0.1.0". Nothing in that message names the
    include path; Super Metroid lost a Windows CI cycle to it. Nothing needs
    the root on the search path, so the template must not put it there.
    """
    template = (REPO_ROOT / "tools" / "new_project" / "templates"
                / "CMakeLists.txt.in").read_text(encoding="utf-8")
    block = template[template.index("target_include_directories("):]
    block = block[:block.index(")")]
    for root in ("${CMAKE_SOURCE_DIR}", "${CMAKE_CURRENT_SOURCE_DIR}",
                 "${PROJECT_SOURCE_DIR}"):
        assert f"\n    {root}\n" not in block, \
            f"template puts the repo root ({root}) on the include path:\n{block}"


def test_the_desktop_host_arms_the_header_shadowing_guard():
    """The template is only the first port; the guard covers every one.

    A port that adds the root itself, or any directory holding a file named
    like a standard header, must fail at configure time with a message that
    says so -- not at compile time inside a system header.
    """
    runner = (REPO_ROOT / "runner" / "runner.cmake").read_text(encoding="utf-8")
    body = runner[runner.index("function(snesrecomp_target_desktop_host"):]
    body = body[:body.index("\nendfunction()")]
    assert "snesrecomp_guard_header_shadowing(${target})" in body, \
        "desktop host no longer arms the header-shadowing guard"
    assert "version" in runner[runner.index(
        "set(SNESRECOMP_STDLIB_EXTENSIONLESS_HEADERS"):], \
        "<version> dropped from the shadowing list -- it is the one that bit"


# Through the same `sh` the scaffold runs under: on Windows a bare `bash`
# can resolve to WSL, which does not see this environment.
_REGEN = ["sh", "tools/regen.sh"]


def test_regen_finds_the_rom_the_wizard_recorded():
    """#130: the wizard records the ROM in rom.cfg and the launcher uses it,
    so regen.sh must too -- the ROM is not at the repo root, and nobody has
    passed --rom or set SNESRECOMP_ROM."""
    with tempfile.TemporaryDirectory() as directory:
        project = _scaffold(pathlib.Path(directory))
        assert (project / "rom.cfg").is_file()
        env = dict(os.environ, SNESRECOMP_ROOT=REPO_ROOT.as_posix(),
                   PYTHON=pathlib.Path(sys.executable).as_posix())
        env.pop("SNESRECOMP_ROM", None)
        result = subprocess.run(
            _REGEN, cwd=project, env=env, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        assert result.returncode == 0, result.stdout
        assert "fixture.sfc" in result.stdout, result.stdout
        assert any((project / "src" / "gen").glob("*.c")), result.stdout

        (project / "rom.cfg").unlink()
        result = subprocess.run(
            _REGEN, cwd=project, env=env, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        assert result.returncode != 0
        assert "rom.cfg" in result.stdout, result.stdout


def _resolve(root, *names, explicit=None):
    sys.path.insert(0, str(REPO_ROOT))
    import snesrecomp_cli
    return snesrecomp_cli.resolve_project_rom(root, list(names), explicit)


def test_project_rom_search_order(tmp_path, monkeypatch):
    monkeypatch.delenv("SNESRECOMP_ROM", raising=False)
    for name in ("explicit.sfc", "env.sfc", "game.sfc", "cached.sfc"):
        (tmp_path / name).write_bytes(b"\0")
    (tmp_path / "rom.cfg").write_text("cached.sfc\n")      # relative to root
    assert _resolve(tmp_path, "game.sfc") == tmp_path / "game.sfc"
    assert _resolve(tmp_path, "absent.sfc") == tmp_path / "cached.sfc"
    monkeypatch.setenv("SNESRECOMP_ROM", str(tmp_path / "env.sfc"))
    assert _resolve(tmp_path, "game.sfc") == tmp_path / "env.sfc"
    assert _resolve(tmp_path, "game.sfc", explicit=str(tmp_path / "explicit.sfc")) \
        == tmp_path / "explicit.sfc"


def test_project_rom_errors_name_their_source(tmp_path, monkeypatch):
    monkeypatch.delenv("SNESRECOMP_ROM", raising=False)
    with pytest.raises(ValueError, match="no ROM found"):
        _resolve(tmp_path, "game.sfc")
    (tmp_path / "rom.cfg").write_text(str(tmp_path / "moved.sfc") + "\n")
    with pytest.raises(ValueError, match="rom.cfg"):
        _resolve(tmp_path, "game.sfc")
    monkeypatch.setenv("SNESRECOMP_ROM", str(tmp_path / "gone.sfc"))
    with pytest.raises(ValueError, match="SNESRECOMP_ROM"):
        _resolve(tmp_path, "game.sfc")


def test_project_rom_never_joins_a_windows_path(tmp_path, monkeypatch):
    """The wizard writes rom.cfg as C:/...; MSYS/Cygwin Python can open that
    but does not call it absolute, and joining it onto the project root
    produced a path that never exists."""
    monkeypatch.delenv("SNESRECOMP_ROM", raising=False)
    (tmp_path / "rom.cfg").write_text("C:/dumps/game.sfc\n")
    checked = []
    real = pathlib.Path.is_file
    def is_file(self):
        checked.append(str(self).replace("\\", "/"))
        return str(self).replace("\\", "/") == "C:/dumps/game.sfc" or real(self)
    monkeypatch.setattr(pathlib.Path, "is_file", is_file)
    assert str(_resolve(tmp_path, "absent.sfc")).replace("\\", "/") == "C:/dumps/game.sfc"
    assert not any(c.endswith("/C:/dumps/game.sfc") for c in checked), checked


def test_scaffold_describes_its_project_for_community_tools():
    import hashlib
    with tempfile.TemporaryDirectory() as directory:
        tmp = pathlib.Path(directory)
        project = _scaffold(tmp)
        doc = json.loads((project / ".recomp.json").read_text(encoding="utf-8"))
        assert doc["game"] == "Fixture Quest"
        assert doc["project"] == "FixtureQuestSNESRecomp"
        assert doc["system"] == "SNES" and doc["toolchain"] == "snesrecomp"
        assert doc["status"] == "exploring" and doc["type"] == "recomp"
        assert doc["original"] == {"region": "USA", "sha1": hashlib.sha1((tmp / "fixture.sfc").read_bytes()).hexdigest()}
        assert "launchers" not in doc and "targets" not in doc
        subprocess.run(["git", "-C", str(project), "ls-files", "--error-unmatch", ".recomp.json"],
                       check=True, capture_output=True,
                       creationflags=0x08000000 if os.name == "nt" else 0)
