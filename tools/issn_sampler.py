"""Summary of a tools/issn_sampler.c capture: per busy thread, where its time goes in calm and in
heavy moments. Needs the unstripped out/issn-probe.exe of the same build and llvm-symbolizer.
    python tools/issn_sampler.py <output.txt> [--calm 57] [--heavy 52] [--threads 4] [--top 14]"""
import argparse
import collections
import re
import subprocess
from pathlib import Path

GUEST = 0x800000000
GUEST_SIZE = 32 << 20
IMAGE_BASE = 0x140000000
# Second Son 1.07 functions already identified (docs/plans/mejoras-rendimiento-2026-11-30.md).
GUEST_NAMES = {0x1695e0: 'compute label wait', 0x53b2b0: 'delay(us)', 0x3f3e00: 'particle lights',
               0x3ee470: 'particle collision join + label wait', 0x3edef0: 'particle readback'}


def cause(stack):
    """What the game's main thread is doing, from its labels (innermost first)."""
    near = ' '.join(stack[1:4])
    if stack[0] == 'game delay(us)' or 'WaitAddress' in near:
        return 'waiting: compute label'
    if stack[0].startswith('game'):
        return 'game code'
    if not any(f in n for n in stack for f in ('DispatchAccessViolation', 'ReadMemory')):
        return 'other'
    if 'waitSemaphores' in near:
        return 'waiting: GPU data (GPU not done yet)'
    if stack[0] == 'ntdll.dll' and ('(atomic_sync.h)' in near or 'atomic_wait' in near):
        return 'waiting: GPU data (command thread busy)'
    return 'page faults'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('capture')
    ap.add_argument('--calm', type=float, default=57)
    ap.add_argument('--heavy', type=float, default=52)
    ap.add_argument('--threads', type=int, default=4)
    ap.add_argument('--top', type=int, default=14)
    ap.add_argument('--exe', default=str(Path(__file__).resolve().parent.parent / 'out' / 'issn-probe.exe'))
    args = ap.parse_args()
    modules, names, samples, fps_at, page_faults = [], {}, [], [], []
    for line in open(args.capture, encoding='utf-8', errors='replace'):
        kind, _, rest = line.rstrip('\n').partition(' ')
        if kind == 'M':
            base, size, name = rest.split(' ', 2)
            modules.append((int(base, 16), int(size, 16), name))
        elif kind == 'T':
            tid, _, name = rest.partition(' ')
            names[int(tid)] = name
        elif kind == 'F':
            fps_at.append(tuple(map(float, rest.split())))
        elif kind == 'E':  # faulting instruction, 0 read / 1 write, address
            part = rest.split()
            page_faults.append((int(part[0]), int(part[1]), int(part[2], 16), part[3] == '1', int(part[4], 16)))
        elif kind == 'S':
            part = rest.split()
            samples.append((int(part[0]), int(part[1]), [int(x, 16) for x in part[2:]]))
    if not samples:
        raise SystemExit('no samples')
    probe, probe_size, _ = modules[0]

    inside = sorted({a - (i > 0) for _, _, s in samples for i, a in enumerate(s) if probe <= a < probe + probe_size})
    asked = '\n'.join(hex(a - probe + IMAGE_BASE) for a in inside) + '\n'
    text = subprocess.run(['llvm-symbolizer', '--obj=' + args.exe, '--functions=short', '--no-inlines'],
                          input=asked, capture_output=True, text=True, check=True).stdout
    symbol = {}
    for address, block in zip(inside, text.split('\n\n')):
        lines = block.strip().splitlines()
        where = re.split(r'[\\/]', lines[1])[-1].rsplit(':', 1)[0] if len(lines) > 1 else '?'
        symbol[address] = (lines[0] if lines else '?', where)

    def label(address, is_return):
        at = address - is_return
        if at in symbol:
            return '%s (%s)' % (symbol[at][0], symbol[at][1].rsplit(':', 1)[0])
        if GUEST <= address < GUEST + GUEST_SIZE:
            offset = address - GUEST
            known = [(o, n) for o, n in GUEST_NAMES.items() if o <= offset < o + 0x400]
            return 'game ' + (known[0][1] if known else '+%#x' % offset)
        for base, size, name in modules:
            if base <= address < base + size:
                return name
        return 'other code'

    def bucket(ms):
        before = [f for t, f in fps_at if t <= ms + 1000 and f]
        if not before:
            return None
        return 'calm' if before[-1] >= args.calm else 'heavy' if before[-1] < args.heavy else 'between'

    count = collections.defaultdict(collections.Counter)  # (bucket, tid) -> samples
    own = collections.defaultdict(collections.Counter)
    total = collections.defaultdict(collections.Counter)
    passes = collections.defaultdict(set)
    causes = collections.defaultdict(collections.Counter)
    game = collections.Counter(t for _, t, s in samples if any(GUEST <= a < GUEST + GUEST_SIZE for a in s))
    game_main = game.most_common(1)[0][0] if game else None
    for ms, tid, stack in samples:
        b = bucket(ms)
        if not b:
            continue
        passes[b].add(ms)
        names_here = [label(a, i > 0) for i, a in enumerate(stack)]
        names_here = names_here[:1] + [n for n in names_here[1:] if not n.startswith('??')]
        count[b][tid] += 1
        if tid == game_main:
            causes[b][cause(names_here)] += 1
        own[b, tid][names_here[0]] += 1
        for n in set(names_here):
            total[b, tid][n] += 1
    for b in ('calm', 'heavy', 'between'):
        if not passes[b]:
            continue
        print(f'\n===== {b}: {len(passes[b])} passes')
        fps = [f for t, f in fps_at if f and bucket(t) == b]
        if fps and causes[b]:
            frame, n = 1000 * len(fps) / sum(fps), sum(causes[b].values())
            print(f'game main thread, {frame:.1f} ms per frame ({sum(fps) / len(fps):.0f} FPS):')
            for w, c in causes[b].most_common():
                print(f'   {frame * c / n:5.1f} ms  {w}')
            at = collections.Counter((rip, write, address >> 12) for ms, tid, rip, write, address in page_faults
                                     if tid == game_main and bucket(ms) == b)
            print('   page faults by exact instruction (the caller chains below can hold stale entries):')
            for (rip, write, page), c in at.most_common(8):
                print(f'   {frame * c / n:5.1f} ms  {label(rip, 0)} {"writes" if write else "reads"} page {page << 12:#x}')
        for tid, n in count[b].most_common(args.threads):
            print(f'\n-- {names.get(tid, "?")} (tid {tid}), {n} samples')
            print('   at that instant: ' + '; '.join(f'{100 * c / n:.0f}% {w}' for w, c in own[b, tid].most_common(6)))
            for w, c in total[b, tid].most_common(args.top):
                print(f'   {100 * c / n:5.1f}%  {w}')


main()
