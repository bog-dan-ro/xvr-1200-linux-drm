#!/usr/bin/env python3
"""Triage a piglit result set: counts, failures grouped, and a reason per failure.

`piglit summary console` gives result codes only.  For a driver bring-up the
useful question is *why* each test failed, and whether the kernel said anything
while it ran.  This reads the raw results.json(.bz2) and prints:

    - totals by result, for tests and for subtests separately
    - every non-pass test, grouped, with the most informative lines of its
      output and its dmesg difference if piglit recorded one

usage: piglit_triage.py <results-dir-or-json> [--full] [--status fail,crash]
"""

import argparse
import bz2
import json
import os
import re
import sys
from collections import Counter, defaultdict

# Lines worth quoting back as a failure reason, most specific first.
REASON_RE = re.compile(
    r'(unsupported|not supported|requires |skipping|'
    r'GL error|glGetError|invalid |'
    r'expected|observed|probe|mismatch|differ|'
    r'failed|failure|assert|abort|segmentation|'
    r'Mesa: |wildcat|WILDCAT)',
    re.IGNORECASE)

NOISE_RE = re.compile(
    r'^(pci id for fd|MESA: warning: wildcat: native draw path|PIGLIT: |$)')

# What the driver itself says it did, keyed by the literal format string in
# mesa/src/gallium/drivers/wildcat/.  A test whose output carries one of these
# did not fail "at GL": the driver reported, in its own words, that it did not
# render what GL asked for.  Order matters -- first match wins, most
# destructive first.
DRIVER_CAUSES = [
    ('no-scanout',
     'no CRTC is scanning out',
     'nothing drawn: the driver found no CRTC, so it has no render target'),
    ('fb-not-scanout',
     'refusing native draw into a',
     'nothing drawn: the GL framebuffer is not the scanout size'),
    ('submit-failed',
     'SUBMIT/',
     'a submission ioctl failed'),
    ('non-triangle-prim',
     'only triangle lists are',
     'geometry dropped: only triangle lists are emitted'),
    ('native-batch-drop',
     'dropping a native batch',
     'geometry dropped for another stated reason'),
    ('texture-unsupported',
     'sampler view target',
     'drawn untextured: sampler view target/format unsupported'),
    ('texture-too-big',
     'cannot upload a',
     'texture upload refused (size/padding)'),
    ('texture-not-resident',
     'could not make a',
     'texture could not be made resident'),
    ('no-colour-attribute',
     'no colour attribute and no lone vec4 constant',
     'drawn white: no colour attribute and no usable constant'),
    ('no-depth-feature',
     'kernel has no native depth feature',
     'depth dropped: kernel does not advertise the feature'),
    ('clear-skipped',
     'typed CLEAR skipped',
     'the typed hardware CLEAR was skipped'),
    ('readback-software',
     'not reading back a',
     'glReadPixels returned software content, not hardware'),
    ('readback-format',
     'no readback for colour-buffer format',
     'no readback path for this colour format'),
]


def load(path):
    if os.path.isdir(path):
        for cand in ('results.json.bz2', 'results.json'):
            p = os.path.join(path, cand)
            if os.path.exists(p):
                path = p
                break
        else:
            sys.exit('no results.json[.bz2] in %s' % path)
    opener = bz2.open if path.endswith('.bz2') else open
    with opener(path, 'rt', errors='replace') as f:
        return json.load(f)


def reasons(test, limit=4):
    """Pull the most informative lines out of a test's output."""
    lines = []
    for stream in ('out', 'err'):
        for line in (test.get(stream) or '').splitlines():
            line = line.strip()
            if not line or NOISE_RE.match(line):
                continue
            if REASON_RE.search(line):
                if line not in lines:
                    lines.append(line)
    if not lines:
        # No matching line: fall back to the last non-noise line of stdout.
        tail = [l.strip() for l in (test.get('out') or '').splitlines()
                if l.strip() and not NOISE_RE.match(l.strip())]
        lines = tail[-1:]
    return lines[:limit]


def group_of(name):
    parts = name.split('@')
    return '@'.join(parts[:2]) if len(parts) > 2 else name


def driver_causes(test):
    """Every driver-reported cause present in a test's output, in table order."""
    text = (test.get('out') or '') + (test.get('err') or '')
    return [c for c in DRIVER_CAUSES if c[1] in text]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('results')
    ap.add_argument('--status', default='fail,crash,timeout,incomplete,warn,'
                                        'dmesg-warn,dmesg-fail',
                    help='comma-separated statuses to detail (default: all non-pass/skip)')
    ap.add_argument('--full', action='store_true',
                    help='print every reason line, not the first few')
    args = ap.parse_args()

    data = load(args.results)
    tests = data['tests']
    wanted = set(args.status.split(','))

    test_counts = Counter()
    sub_counts = Counter()
    for name, t in tests.items():
        test_counts[str(t['result'])] += 1
        for sub, res in (t.get('subtests') or {}).items():
            if sub == '__type__':
                continue
            sub_counts[str(res)] += 1

    print('=== totals (top-level tests: %d)' % len(tests))
    for k, v in sorted(test_counts.items(), key=lambda kv: -kv[1]):
        print('  %-12s %5d' % (k, v))
    if sub_counts:
        print('=== totals (subtests: %d)' % sum(sub_counts.values()))
        for k, v in sorted(sub_counts.items(), key=lambda kv: -kv[1]):
            print('  %-12s %5d' % (k, v))

    print()
    print('=== per group')
    per_group = defaultdict(Counter)
    for name, t in tests.items():
        per_group[group_of(name)][str(t['result'])] += 1
    for g in sorted(per_group):
        c = per_group[g]
        total = sum(c.values())
        bits = ' '.join('%s=%d' % (k, v) for k, v in sorted(c.items()))
        print('  %-40s %4d   %s' % (g, total, bits))

    print()
    print('=== why, in the driver\'s own words')
    print('    (a test can report more than one cause; "primary" is the first')
    print('     match in table order, and every match is counted separately)')
    primary = Counter()
    any_cause = Counter()
    clean = Counter()
    for name, t in tests.items():
        res = str(t['result'])
        causes = driver_causes(t)
        if causes:
            primary[causes[0][0]] += 1
            for c in causes:
                any_cause[c[0]] += 1
        elif res not in ('skip',):
            clean[res] += 1
    print('  primary cause               tests   any-mention   meaning')
    for key, _sub, meaning in DRIVER_CAUSES:
        if any_cause[key]:
            print('  %-24s %6d %10d      %s'
                  % (key, primary[key], any_cause[key], meaning))
    print('  %-24s %6d' % ('(no driver complaint)', sum(clean.values())),
          end='')
    print('              ' + ' '.join('%s=%d' % kv for kv in sorted(clean.items())))

    print()
    print('=== detail: %s' % ','.join(sorted(wanted)))
    dmesg_seen = 0
    for name in sorted(tests):
        t = tests[name]
        if str(t['result']) not in wanted:
            continue
        print()
        print('--- %s  [%s]' % (name, t['result']))
        causes = driver_causes(t)
        if causes:
            print('      driver: %s' % ', '.join(c[0] for c in causes))
        for line in reasons(t, 1000 if args.full else 4):
            print('      %s' % line[:200])
        subs = {k: str(v) for k, v in (t.get('subtests') or {}).items()
                if k != '__type__'}
        bad = {k: v for k, v in subs.items() if v not in ('pass', 'skip')}
        if bad:
            print('      subtests: %d total, %d not passing; first few:'
                  % (len(subs), len(bad)))
            for k in sorted(bad)[:8]:
                print('        %s: %s' % (k, bad[k]))
        dm = t.get('dmesg')
        if dm:
            dmesg_seen += 1
            print('      DMESG:')
            for line in dm.splitlines()[:10]:
                print('        %s' % line)

    print()
    print('=== tests with a kernel-log difference: %d' % dmesg_seen)


if __name__ == '__main__':
    main()
