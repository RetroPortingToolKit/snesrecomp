# Building any ROM as a native project

`tools/build_rom/build_rom.sh` takes one ROM and produces a native, runnable SNESRecomp project in a private work
directory: it scaffolds the project (the same scaffolder as [GAME_PROJECT_SETUP.md](GAME_PROJECT_SETUP.md)), seeds the
compile list from the ROM, generates the C, keeps routines that cannot run compiled interpreted, and builds. It is meant
for trying a ROM quickly (a retail game, a homebrew test ROM, a patched ROM) and for tests that need the same build
repeatedly; a title you maintain is built with [TITLE_BUILD.md](TITLE_BUILD.md) from its own repository.

```sh
tools/build_rom/build_rom.sh --rom game.sfc [--name NAME] [--work DIR]
```

At the end it prints the project path and the command that runs it. Everything is created under `--work` (default
`./work-NAME`), which is not meant to be committed. The ROM can be LoROM, HiROM, ExHiROM, S-DD1 or SA-1 (see
[COMPILE_LIST_SEEDING.md](COMPILE_LIST_SEEDING.md)); a 512-byte copier header is dropped.

## Steps

1. (optional) apply a BPS or IPS patch to a base ROM, `tools/build_rom/patch.py`;
2. drop a copier header and read the cartridge mapping, `tools/build_rom/prepare_rom.py`;
3. scaffold a project with `tools/new_project/setup_project.sh` of the framework checkout in use, and pin the project's
   `snesrecomp` to that checkout's committed `HEAD`;
4. seed `recomp/symbols.toml` with `tools/compile_list/static_seed.py` (and `dyn_seed.py` for each `--coverage` file);
5. generate the C (`tools/regen.sh` of the project) with `instruction_blocks`, `region_paced` and `aot_resume` on;
6. `tools/compile_list/stack_idioms.py --apply`, regenerating until no routine is newly set to interpreted
   ([STACK_IDIOM_PASS.md](STACK_IDIOM_PASS.md));
7. configure and build with CMake/Ninja (ccache when installed, `NO_CCACHE=1` turns it off).

Needs `git`, Python 3.11+, `clang`, `cmake`, `ninja`, the SDL3 development files and Rust (`cargo`).

## Options

| option | meaning |
|---|---|
| `--rom FILE` | the ROM (or the base ROM when `--patch` is given) |
| `--patch FILE` | BPS or IPS patch for `--rom` (below) |
| `--name NAME` | short name; the ROM is written to `WORK/NAME.sfc` and the project is `NameSNESRecomp`. Default: from the file name |
| `--work DIR` | work directory, one project per directory. Default `./work-NAME` |
| `--framework DIR` | build with this snesrecomp checkout at its committed `HEAD` (templates, generator and the project's framework copy); default the checkout the script is in. Uncommitted changes are refused |
| `--interpreted` | compile nothing: the interpreter-only reference build, for comparisons |
| `--no-build` | stop after generating the C |
| `--rebuild` | with `--work DIR` of an earlier build and `--framework DIR`: move the project to that framework commit, regenerate only if the recompiler or its inputs changed, rebuild incrementally. Same result as a fresh build at that commit; refuses (exit 3) when the scaffold templates changed |
| `--coverage FILE` | also seed from a coverage capture of an interpreter run (`dyn_seed.py`); repeatable |
| `--entries FILE`, `--dispatch-ptr ADDR`, `--dispatch-ptr-long ADDR`, `--no-reset-sim` | passed to `static_seed.py` |

Several framework commits can be compared by building one ROM with `--framework` pointing at checkouts of each; a local
path needs `GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=protocol.file.allow GIT_CONFIG_VALUE_0=always` in the environment for the
project's submodule fetch.

## Building from a base ROM plus a patch

```sh
tools/build_rom/build_rom.sh --rom base.sfc --patch changes.bps --name mychanges
```

`patch.py` applies BPS (source, target and patch CRC32 checked) and IPS (RLE records and the truncation trailer). The
result is always unheadered. A patch made against a ROM with a copier header is handled: BPS names the CRC32 of the
source it wants, so the layout is known; IPS does not, so both layouts are tried and the one that gives a valid SNES
header (and, if both do, the one whose internal checksum adds up) is kept. A BPS made for a different base ROM is
refused with the CRC32 it expected. A patched ROM that you already have needs no `--patch`: `--rom patched.sfc`.

`patch.py` can also be used alone: `python3 -I tools/build_rom/patch.py BASE.sfc PATCH OUT.sfc`.

## ROMs whose code the vectors do not reach

The default seeding is a descent from the CPU vectors, plus what the start-up code leaves in RAM. A ROM that is a
patched version of a base ROM often routes the game through the base ROM's dispatchers, so the descent from the patched
vectors sees only part of the code. Give `static_seed.py` the base ROM's entry points as a file you make from the base
ROM yourself (`static_seed.py --write-entries BASE.sfc entries.txt`, addresses and widths only) with `--entries`, and
the addresses of any inline-table dispatch helper with `--dispatch-ptr` / `--dispatch-ptr-long`. See
[COMPILE_LIST_SEEDING.md](COMPILE_LIST_SEEDING.md). Nothing derived from a game is kept in the framework.

## Dependencies on the runner

The build itself needs only the scaffolder, the generator and the project's CMake. The tools under `tools/tas/` need
runner features that are described in TAS_TIERS.md.
