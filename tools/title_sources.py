"""The checkouts a title is built from, and which of them pins which.

A title pins the engine (`snesrecomp`) and the launcher (`recomp-ui`) as
submodules. A derived title (title.json "base_title", docs/TITLE_BUILD.md)
pins only its base title; the base pins the engine and the launcher.

  python title_sources.py --title DIR [--metadata FILE] base|engine|ui

prints one path for scripts (nothing for the base of a title without one)."""
import argparse
import json
from pathlib import Path, PurePosixPath
import subprocess
import sys
from typing import NamedTuple, Optional

sys.path.insert(0, str(Path(__file__).resolve().parent))
from build_identity import born, input_tree

ENGINE = Path(__file__).resolve().parents[1]


class Pin(NamedTuple):
    owner: Path         # the checkout whose commit records the revision
    path: str           # the submodule's path in it
    checkout: Path      # the checkout compiled for it
    name: str


class TitleSources(NamedTuple):
    title: Path
    base: Optional[Path]
    engine: Path            # the engine these tools belong to: the one compiled
    engine_checkout: Path   # the submodule folder of the engine
    ui: Path
    pins: tuple

    @property
    def roots(self):
        return tuple(r for r in (self.title, self.base, self.engine, self.ui) if r is not None)


def resolve(title, metadata=None, ui=None):
    """METADATA: the parsed title metadata, or its file's name in the title
    (default title.json). UI: a launcher checkout given instead of the pinned
    folder."""
    title = Path(title).resolve()
    if not isinstance(metadata, dict):
        file = title / (metadata or 'title.json')
        # Titles older than title.json have no base either.
        metadata = json.loads(file.read_text(encoding='utf-8')) if metadata or file.is_file() else {}
    base = None
    folder = metadata.get('base_title')
    if folder is not None:
        path = PurePosixPath(folder) if isinstance(folder, str) else None
        if path is None or not path.parts or path.is_absolute() or '..' in path.parts or '\\' in folder or ':' in folder:
            raise ValueError(f'base_title must name a folder inside the title: {folder!r}')
        base = title.joinpath(*path.parts)
        folder = path.as_posix()
        if not base.is_dir():
            raise ValueError(f"The base title's checkout is missing: {base}")
    owner = base or title
    ui = Path(ui).resolve() if ui else owner / 'recomp-ui'
    pins = ((Pin(title, folder, base, 'base title'),) if base else ()) + (
        Pin(owner, 'snesrecomp', ENGINE, 'engine'), Pin(owner, 'recomp-ui', ui, 'UI'))
    return TitleSources(title, base, ENGINE, owner / 'snesrecomp', ui, pins)


def git(root, *args):
    return subprocess.check_output(['git', '-C', str(root), *args], text=True).strip()


def assert_clean(sources):
    """Every checkout is one, has commits and has no uncommitted changes."""
    changed = []
    for root in sources.roots:
        if not root.is_dir() or Path(git(root, 'rev-parse', '--show-toplevel')).resolve() != root.resolve():
            raise ValueError(f'Release source is not an initialized checkout: {root}')
        if not born(root):
            raise ValueError(f'Release source has no commits yet: {root}\n'
                             'Commit it (with its submodules pinned) before packaging.')
        changes = subprocess.check_output(['git', '-C', str(root), 'status', '--porcelain',
                                           '--untracked-files=normal', '--ignore-submodules=none'], text=True)
        if changes:
            changed.append(f'Release source has uncommitted changes: {root}\n{changes.rstrip()}')
    if changed:
        raise ValueError('\n'.join(changed))


def pinned(pin):
    """The commit PIN's owner records for it."""
    entry = git(pin.owner, 'ls-tree', 'HEAD', '--', pin.path).split()
    if len(entry) < 3 or entry[1] != 'commit':
        raise ValueError(f'{pin.owner} does not pin its {pin.name} as a submodule: {pin.path}')
    return entry[2]


def assert_history(sources, purpose):
    """Every checkout is on its default history (a release) or shares it (a
    review), and is the revision its owner pins."""
    def ancestor(root, commit, tip):
        return subprocess.run(['git', '-C', str(root), 'merge-base', '--is-ancestor', commit, tip],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0
    for root in sources.roots:
        default = git(root, 'symbolic-ref', '--quiet', 'refs/remotes/origin/HEAD')
        commit = git(root, 'rev-parse', 'HEAD')
        valid = (ancestor(root, commit, default) if purpose == 'release'
                 else bool(git(root, 'merge-base', commit, default)))
        if not valid:
            raise ValueError('Source is outside its required default history: ' + str(root))
    for pin in sources.pins:
        commit = pinned(pin)
        owner = 'Title' if pin.owner == sources.title else 'Base title'
        if pin.name == 'engine':
            # Packaging-only files may differ from the pinned engine.
            if input_tree(pin.checkout, commit, 'engine') != input_tree(pin.checkout, 'HEAD', 'engine'):
                raise ValueError(f'{owner} engine pin differs from the compiled engine inputs')
        elif commit != git(pin.checkout, 'rev-parse', 'HEAD'):
            raise ValueError(f'{owner} {pin.name} pin differs from the actual {pin.name} checkout')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--title', type=Path, default=Path.cwd())
    parser.add_argument('--metadata')
    parser.add_argument('what', choices=('base', 'engine', 'ui'))
    args = parser.parse_args()
    found = resolve(args.title, args.metadata)
    path = {'base': found.base, 'engine': found.engine_checkout, 'ui': found.ui}[args.what]
    if path is not None:
        print(path.as_posix())


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError) as exc:
        print(f'title_sources: {exc}', file=sys.stderr)
        raise SystemExit(1)
