#!/usr/bin/env python3
# Local clang-tidy check for the Asahi host and graphics code. Two commands:
#   compdb  exports the profile build's CMake compile database, filtered to C sources.
#   tidy    runs clang-tidy (the checks in .clang-tidy) on every source of the database and counts its findings per file and check, without line numbers, so that moving code does not
#           change them. The counts are a ratchet, as dm/tools/lint_python.py's: more findings than dm/tools/lint_c_baseline.tsv lists for a file and check fail (a new one), and so
#           do fewer (a fixed finding still listed: run --update). So the baseline only shrinks:
#             --update      lowers counts to what the code has now and drops fixed entries; it never adds one (a new finding is fixed, or, when it is a false positive, silenced
#                           on its line with `// NOLINT(<check>)` and a reason)
#             --rebaseline  writes every current finding: only with a raised LLVM version, whose findings change with it
#             --against REV fails when the baseline has an entry or a count that REV's has not, unless LLVM_VERSION increased since REV
#           --report FILE writes every finding with its line. Sources named on the command line are checked alone: quicker while fixing, but such a run does not report fixed
#           findings (a file's findings also come from the sources including it).
# Under GitHub Actions, tidy also writes to the job summary.
# Use clang-tidy from PATH or set LLVM to a release directory containing bin/clang-tidy.
# The baseline names its LLVM version. When the workflow has an LLVM pin, --against uses it to detect upgrades.
# Usage: lint_c.py compdb [--game ID] | tidy [--update | --rebaseline] [--against REV] [--report FILE] [-j N] [FILE...]
import argparse, collections, concurrent.futures, json, os, pathlib, re, shutil, subprocess, sys

REPO = pathlib.Path(__file__).resolve().parents[2]
DB_DIR = REPO / 'dm' / 'host' / 'gen'
BASELINE = REPO / 'dm' / 'tools' / 'lint_c_baseline.tsv'
WORKFLOW = '.github/workflows/lint-c.yml'
LINT_DIRS = ('dm/host/', 'dm/gfx/', 'src/')
SKIP = ('dm/third_party/', 'dm/host/gen/', 'dm/gfx/nvn/include/')   # third-party code, generated headers, the NVN API header
DEFAULT_GAME = '010015100B514000'

def llvm_tool(name):
    if os.environ.get('LLVM'):
        p = pathlib.Path(os.environ['LLVM']) / 'bin' / name
        if p.exists(): return str(p)
        sys.exit(f'{p} not found (LLVM={os.environ["LLVM"]})')
    if path := shutil.which(name):
        return path
    sys.exit(f'{name} not found: install it or set LLVM=<LLVM folder>')

def rel(p):
    try: return pathlib.Path(p).resolve().relative_to(REPO).as_posix()
    except ValueError: return None

def linted(r):
    return r is not None and r.startswith(LINT_DIRS) and not r.startswith(SKIP)

# ---------- compile database ----------
def compdb(game):
    build = DB_DIR / 'asahi'
    subprocess.run(['cmake', '-S', str(REPO), '-B', str(build), '-G', 'Ninja',
                    '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON',
                    '-DNXNATIVE_BUILD_TESTS=ON', '-DNXNATIVE_BUILD_HOST=ON',
                    f'-DNXNATIVE_GAME={game}'], check=True)
    subprocess.run(['cmake', '--build', str(build), '--target', 'game_profile'], check=True)
    commands = json.loads((build / 'compile_commands.json').read_text())
    db = merge_entries(entry for entry in commands if entry['file'].endswith('.c'))
    (DB_DIR / 'compile_commands.json').write_text(json.dumps(db, indent=1) + '\n')
    print(f'{DB_DIR.relative_to(REPO)}/compile_commands.json: {len(db)} sources')
    return db


def merge_entries(es):
    # Keep the first compilation command per source and sort by file.
    db, seen = [], set()
    for e in es:
        r = rel(e['file'])
        if linted(r) and r not in seen: seen.add(r); db.append(e)
    return sorted(db, key=lambda e: e['file'])

# ---------- clang-tidy ----------
DIAG = re.compile(r'^(.+?):(\d+):(\d+): (warning|error): (.*?) \[([^\]]+)\]$')

def tidy_one(tool, f):
    r = subprocess.run([tool, '-p', str(DB_DIR), '--quiet', f], capture_output=True, text=True, cwd=REPO)
    if r.returncode < 0 or 'PLEASE submit a bug report' in r.stderr:   # a crash would otherwise read as a file without findings
        sys.exit(f'[RED] lint_c: clang-tidy crashed on {rel(f)} (exit {r.returncode}):\n{r.stderr[-4000:]}')
    return f, parse_diags(r.stdout)

def parse_diags(text):
    # clang-tidy's findings in dm/host and dm/gfx as (file, line, column, check, message); a finding of several checks counts for each
    out = []
    for line in text.split('\n'):
        m = DIAG.match(line)
        if not m: continue
        path, ln, col, _, msg, checks = m.groups()
        r = rel(path)
        if not linted(r): continue
        for check in checks.split(','):
            # the compiler's own warnings are the build's to report; a parse error is kept (the file was not fully checked)
            if check.startswith('clang-diagnostic-') and check != 'clang-diagnostic-error': continue
            out.append((r, int(ln), int(col), check, msg))
    return out

def parse_baseline(text):
    base = collections.Counter()
    for line in text.split('\n'):
        if line and not line.startswith('#'):
            f, check, n = line.split('\t'); base[(f, check)] = int(n)
    return base

def baseline_llvm(text):
    # the LLVM version a baseline was made with (its header), or None
    m = re.search(r'^#.*Made with LLVM (\d+\.\d+\.\d+)', text, re.M)
    return m.group(1) if m else None

def read_baseline():
    return parse_baseline(BASELINE.read_text()) if BASELINE.exists() else collections.Counter()

def compare(counts, base, partial=False):
    # the file/check pairs above the baseline (worse: new findings) and below it (better: fixed findings still listed), each as ((file, check), now, baseline); both fail.
    # A partial run (some sources) finds nothing fixed: a file's findings can come from other sources too (a header, or a test that includes the .c or .m file it tests)
    worse = [(k, n, base.get(k, 0)) for k, n in sorted(counts.items()) if n > base.get(k, 0)]
    better = [] if partial else [(k, counts.get(k, 0), b) for k, b in sorted(base.items()) if counts.get(k, 0) < b]
    return worse, better

def shrink(base, counts):
    # --update: every count lowered to what the code has now, fixed entries dropped, nothing added
    return collections.Counter({k: min(n, counts.get(k, 0)) for k, n in base.items() if min(n, counts.get(k, 0)) > 0})

def summary(text):
    # GitHub's job summary, when running there
    if os.environ.get('GITHUB_STEP_SUMMARY'):
        with open(os.environ['GITHUB_STEP_SUMMARY'], 'a') as f: f.write(text + '\n')

def write_baseline(counts, version):
    lines = ['# clang-tidy findings of dm/host and dm/gfx per file and check (dm/tools/lint_c.py tidy; checks in .clang-tidy), the ratchet CI holds pull requests to. It only',
             '# shrinks: after fixing findings, python3 dm/tools/lint_c.py compdb && python3 dm/tools/lint_c.py tidy --update; a new finding is fixed, or silenced on its line with',
             f'# // NOLINT(<check>) and a reason. Never edit by hand to add. Made with {version}.',
             '# file\tcheck\tfindings']
    lines += [f'{f}\t{c}\t{n}' for (f, c), n in sorted(counts.items()) if n > 0]
    BASELINE.write_text('\n'.join(lines) + '\n')

def git(*a): return subprocess.run(['git', *a], cwd=REPO, capture_output=True, text=True)

def llvm_pin(text):
    # LLVM_VERSION from a workflow file as a tuple, or None
    m = re.search(r'^\s+LLVM_VERSION: (\d+)\.(\d+)\.(\d+)$', text, re.M)
    return tuple(map(int, m.groups())) if m else None

def against(rev, base):
    # the baseline may not gain entries or counts over REV's, unless LLVM_VERSION was raised since (a new LLVM finds other things: --rebaseline)
    old = git('show', f'{rev}:{BASELINE.relative_to(REPO).as_posix()}')
    if old.returncode: print(f'lint_c: no baseline at {rev}: nothing to compare'); return 0
    workflow = REPO / WORKFLOW
    before = llvm_pin(git('show', f'{rev}:{WORKFLOW}').stdout)
    after = llvm_pin(workflow.read_text()) if workflow.is_file() else None
    if before is not None and after is not None and after > before: print(f'lint_c: LLVM_VERSION raised since {rev}: the baseline may be rewritten'); return 0
    was = parse_baseline(old.stdout)
    grown = [(k, n, was.get(k, 0)) for k, n in sorted(base.items()) if n > was.get(k, 0)]
    for (f, c), n, w in grown: print(f'::error file={BASELINE.relative_to(REPO).as_posix()}::baseline grew: {f} {c} {w} -> {n}')
    if grown: print(f'lint_c: the baseline gained {len(grown)} entries over {rev}: fix the new findings instead, or silence a false positive with // NOLINT(<check>) (it only shrinks)')
    return 1 if grown else 0

def tidy(args):
    tool = llvm_tool('clang-tidy')
    version = re.search(r'LLVM version (\S+)', subprocess.run([tool, '--version'], capture_output=True, text=True).stdout)
    version = f'LLVM {version.group(1)}' if version else 'an unknown LLVM'
    dbf = DB_DIR / 'compile_commands.json'
    if not dbf.exists(): sys.exit(f'{dbf.relative_to(REPO)} is missing: run lint_c.py compdb first')
    if (args.update or args.rebaseline) and args.files: sys.exit('--update and --rebaseline write the whole baseline: run them without files')
    files = [e['file'] for e in json.loads(dbf.read_text())]
    if args.files: files = [str((REPO / f).resolve()) for f in args.files]
    found = set()
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as ex:
        for i, (f, out) in enumerate(ex.map(lambda f: tidy_one(tool, f), files)):
            found.update(out)   # a header's finding comes once from every source that includes it
            print(f'[{i + 1}/{len(files)}] {rel(f)}: {sum(1 for o in out if o[0] == rel(f))} findings', flush=True)
    found = sorted(found)
    counts = collections.Counter((f, c) for f, _, _, c, _ in found)
    if args.report:
        pathlib.Path(args.report).write_text(''.join(f'{f}:{l}:{c}: {msg} [{chk}]\n' for f, l, c, chk, msg in found))
    print(f'{version}: {len(found)} findings in {len({f for f, _ in counts})} files, {len(counts)} file/check pairs')
    if args.rebaseline:
        write_baseline(counts, version); print(f'wrote {BASELINE.relative_to(REPO)}'); return 0
    base = read_baseline()
    made = baseline_llvm(BASELINE.read_text()) if BASELINE.exists() else None
    if made and made.split('.')[0] != version.removeprefix('LLVM ').split('.')[0]:
        print(f'::warning::the baseline was made with LLVM {made}, this is {version}: another major version finds other things')
    if args.update:
        shrunk = shrink(base, counts)
        write_baseline(shrunk, f'LLVM {made}' if made else version)
        print(f'lint_c: baseline {sum(base.values())} -> {sum(shrunk.values())} findings'); base = shrunk
    worse, better = compare(counts, base, partial=bool(args.files))
    md = []
    for (f, c), n, b in worse:
        print(f'{f}: {c}: {n} findings, the baseline has {b}')
        md.append(f'- `{f}` {c}: {n} findings, the baseline has {b}')
        for ff, l, col, cc, msg in found:   # each finding of the pair, annotated on its line: which of them is new, counts cannot tell
            if ff == f and cc == c: print(f'::error file={f},line={l},col={col}::{msg} [{c}] ({n} in this file, the baseline has {b})'); md.append(f'  - line {l}: {msg}')
    for (f, c), n, b in better:
        print(f'::error file={f}::{c}: {n} findings, the baseline still has {b}: shrink it (python3 dm/tools/lint_c.py tidy --update)')
    line = f'baseline {sum(base.values())} findings; {len(worse)} file/check pairs above it, {len(better)} below it'
    print(line)
    summary(f'### clang-tidy ({version})\n\n{len(found)} findings, {line}.'
            + ('\n\nNew findings (fix them, or silence a false positive on its line with `// NOLINT(<check>)` and a reason):\n\n' + '\n'.join(md) if worse else '')
            + (f'\n\n{len(better)} file/check pairs are below the baseline: `python3 dm/tools/lint_c.py tidy --update` shrinks it.' if better else ''))
    rc = 1 if worse or better else 0
    if args.against: rc |= against(args.against, base)
    return rc

def main():
    ap = argparse.ArgumentParser(description='Asahi C lint with clang-tidy and a ratchet baseline')
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('compdb'); p.add_argument('--game', default=os.environ.get('GAME') or DEFAULT_GAME)
    p = sub.add_parser('tidy')
    g = p.add_mutually_exclusive_group()
    g.add_argument('--update', action='store_true', help='shrink the baseline to the findings the code still has')
    g.add_argument('--rebaseline', action='store_true', help='write every current finding (only after raising LLVM_VERSION)')
    p.add_argument('--against', metavar='REV', help='also fail when the baseline grew over the one at REV')
    p.add_argument('--report'); p.add_argument('-j', '--jobs', type=int, default=os.cpu_count())
    p.add_argument('files', nargs='*')
    a = ap.parse_args()
    if a.cmd == 'compdb': compdb(a.game); return 0
    return tidy(a)

if __name__ == '__main__':
    sys.exit(main())
