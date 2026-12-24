"""Seed a project's compile list from a coverage capture of an interpreted run.

    python3 -I seed_coverage.py PROJECT_DIR COVERAGE_FILE...

COVERAGE_FILE are the .json/.jsonl files a run with SNESRECOMP_COVERAGE_DIR=D --coverage-capture=on writes under D.
Every call entry the interpreter had to take (candidate_requires_analysis_and_replay in snesrecomp's
tools/tier2_ingest.py) becomes a [[func]] cov_XXXXXX with emit = true in PROJECT_DIR/recomp/symbols.toml, one per
address, with the M/X it was entered with most often. Addresses already listed are left alone, so a hand fix
(emit = false) survives reseeding. Landings inside functions and RAM code are not seeded.
Afterwards regenerate (tools/regen.sh) and build; docs/COMPILE_LIST_SEEDING.md lists the steps.
"""
import collections, json, os, re, subprocess, sys


def discoveries(project, files):
    tool = os.path.join(project, 'snesrecomp', 'tools', 'tier2_ingest.py')
    r = subprocess.run([sys.executable, '-I', tool, *files, '--json'], cwd=project, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f'seed_coverage.py: tier2_ingest failed:\n{r.stderr[-2000:]}')
    return json.loads(r.stdout)['discoveries']


def listed(symbols):
    """{(bank & 0x7F, addr)} already in symbols.toml, either LoROM mirror."""
    text = open(symbols).read()
    out = set()
    for block in text.split('[[func]]')[1:]:
        a, b = re.search(r'addr\s*=\s*"([0-9a-fA-F]+)"', block), re.search(r'bank\s*=\s*(\d+)', block)
        if a and b:
            out.add((int(b[1]) & 0x7F, int(a[1], 16)))
    return out


def main():
    if len(sys.argv) < 3:
        print(__doc__); return 2
    project, files = sys.argv[1], sys.argv[2:]
    symbols = os.path.join(project, 'recomp', 'symbols.toml')
    votes = collections.defaultdict(collections.Counter)
    for row in discoveries(project, files):
        if row['candidate_status'] != 'candidate_requires_analysis_and_replay':
            continue
        m = re.fullmatch(r'M([01])X([01])', row.get('entry_mx', ''))
        if not m or row.get('emulation'):
            continue
        pc = int(str(row['rom_pc24']), 0)
        votes[pc][(int(m[1]), int(m[2]))] += row.get('observed_hits', 0) + 1
    have = listed(symbols)
    added = []
    with open(symbols, 'a') as f:
        for pc in sorted(votes):
            bank, addr = pc >> 16, pc & 0xFFFF
            if (bank & 0x7F, addr) in have or addr < 0x8000:
                continue
            (mm, xx), _ = votes[pc].most_common(1)[0]
            f.write(f'\n[[func]]\nname = "cov_{pc:06X}"\naddr = "{addr:x}"\nbank = {bank}\nentry_m = {mm}\n'
                    f'entry_x = {xx}\nemit = true\nnote = "coverage capture"\n')
            added.append(pc)
    print(f'{len(added)} function(s) seeded from {len(votes)} observed entries into {symbols}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
