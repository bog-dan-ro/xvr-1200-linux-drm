#!/usr/bin/env python3
"""objcmp.py A.o B.o -- per-function text size and instruction-count comparison.
C++ static functions are demangled and their parameter lists stripped so the
names line up with the C build's."""
import re, subprocess, sys
def funcs(path):
    out = subprocess.run(['objdump', '-d', '--no-show-raw-insn', '-C', path], capture_output=True, text=True).stdout
    res, name, n = {}, None, 0
    for line in out.splitlines():
        m = re.match(r'^[0-9a-f]+ <(.+)>:$', line)
        if m:
            if name: res[name] = n
            name, n = re.sub(r'\(.*$', '', m.group(1)), 0
            continue
        if re.match(r'^\s*[0-9a-f]+:\s+\S', line): n += 1
    if name: res[name] = n
    return res
def sizes(path):
    out = subprocess.run(['nm', '-S', '-C', path], capture_output=True, text=True).stdout
    res = {}
    for line in out.splitlines():
        p = line.split(None, 3)
        if len(p) == 4 and p[2] in 'tTwW':
            res[re.sub(r'\(.*$', '', p[3])] = int(p[1], 16)
    return res
a, b = sys.argv[1:3]
fa, fb, sa, sb = funcs(a), funcs(b), sizes(a), sizes(b)
names = sorted(set(fa) | set(fb))
same = diff = onlya = onlyb = 0
rows = []
for nme in names:
    if nme not in fa: onlyb += 1; rows.append((nme, None, fb[nme])); continue
    if nme not in fb: onlya += 1; rows.append((nme, fa[nme], None)); continue
    if fa[nme] == fb[nme]: same += 1
    else: diff += 1; rows.append((nme, fa[nme], fb[nme]))
print(f'{a.split("/")[-1]} vs {b.split("/")[-1]}: functions {len(fa)} vs {len(fb)}; '
      f'identical instruction count {same}, different {diff}, only-in-A {onlya}, only-in-B {onlyb}')
print(f'total instructions {sum(fa.values())} vs {sum(fb.values())}; total text bytes {sum(sa.values())} vs {sum(sb.values())}')
for nme, x, y in sorted(rows, key=lambda r: -abs((r[1] or 0) - (r[2] or 0)))[:25]:
    print(f'  {str(x):>6} {str(y):>6}  {nme}')
