#!/usr/bin/env python3
"""regaudit — decode every Cougar bank-load word in the tree and say which
registers we actually drive.

"What silicon do we still never touch?" used to be archaeology: grep for
0x61xxxxxx, decode the mask by hand, guess which files count as a producer.
This makes it a query.

    make regaudit                  the report
    tests/regaudit.py --sites      one line per decoded site (refactor oracle)
    tests/regaudit.py --unused     just the unused offsets, one per line

The register map, the four bank windows and the load formula all come from
drm-wildcat/wildcat_cougar_regs.h, which is parsed rather than duplicated: this
script cannot disagree with the header the driver compiles against.

Both spellings are decoded, so the report is the same before and after a file
adopts the header:
  * a raw literal            0x63000080
  * a macro expression       WC_CG_LOAD(0x63, CG_ADTSTCTRL)
                             WC_CG_LOAD_RANGE(0x64, CG_WNDORG, CG_MSKCTRL)
                             WC_CG_OPCODE(0x62)          (mask built at run time)
  * a named captured word    WC_CG_TEX_SAMPLER_GROUP
and an OR-chain of those is folded into the single word it emits.

Comments and string literals are stripped first: a word quoted in prose is
documentation, not a register write.
"""

import argparse
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
HEADER = os.path.join(ROOT, "drm-wildcat", "wildcat_cougar_regs.h")

# ---------------------------------------------------------------------------
# Words in the 0x61-0x64 range that are NOT bank loads.  Each one is a real
# command word (or datum) whose high byte merely collides with a bank opcode,
# so decoding it through the bank formula would invent register writes.
# ---------------------------------------------------------------------------
NOT_A_BANK_LOAD = {
    0x61C00000: "Tomcat geometry PRIMITIVE TERMINATOR; consumed by the "
                "geometry microcode, never by the Cougar bank decoder",
    0x6201433A: "geometry BEGIN word for triangles (vertex mode + exec fn)",
    0x62810300: "geometry BEGIN word for points",
    0x62811315: "geometry BEGIN word for lines",
    0x6201736F: "geometry BEGIN word for quads (ABI 1.51)",
    0x61818377: "geometry BEGIN word for quad strips (ABI 1.51)",
    0x62019252: "geometry BEGIN word for polygons (ABI 1.51)",
    0x61815342: "geometry BEGIN word for triangle strips (ABI 1.108)",
    0x61816252: "geometry BEGIN word for triangle fans (ABI 1.108)",
    0x62812321: "geometry BEGIN word for line loops (ABI 1.109)",
    0x62813321: "geometry BEGIN word for line strips (ABI 1.109)",
    0x64626D65: "ASCII pattern in tests/probe/wcmembench.c, not a command word",
}

# Files whose bank literals are the MAP or its oracle, not a producer.
SKIP_BASENAMES = {"wildcat_cougar_regs.h", "regaudit.py"}

# Precedence when several roles reach one register.  A GL or KMS/2D producer
# means a driver path computes the value; the BOOTSTRAP block means the register
# is merely INITIALISED by the vendor default state we replay verbatim.  The
# validator only mirrors a word a client is allowed to send, and a test or
# oracle mentioning a word is not a driver write at all -- so both rank last,
# and either of them alone is worth surfacing as its own class.
ROLE_ORDER = ["GL-CLIENT", "GL-MESA", "KMS-2D", "BOOTSTRAP", "VALIDATOR", "TEST"]


def role_for(relpath):
    """Classify a source file by what emitting a word from it means."""
    if relpath.startswith("mesa/"):
        return "GL-MESA"
    if relpath.startswith("drm-wildcat/tests/"):
        return "TEST"
    base = os.path.basename(relpath)
    if base == "wildcat_3d_bootstrap.h":
        return "BOOTSTRAP"
    if base == "wildcat_3d_client.h":
        return "GL-CLIENT"
    if base == "wildcat_main.c":
        return "VALIDATOR"
    return "KMS-2D"


SCAN_DIRS = [
    "drm-wildcat",
    os.path.join("mesa", "src", "gallium", "drivers", "wildcat"),
]
SCAN_EXTS = (".c", ".h", ".cpp", ".py")


# ---------------------------------------------------------------------------
# comment / string stripping
# ---------------------------------------------------------------------------
def strip_noncode(text, is_python):
    """Blank out comments and string literals, preserving byte offsets so line
    numbers and spans stay exact."""
    out = list(text)
    n = len(text)
    i = 0
    while i < n:
        c = text[i]
        if is_python:
            if c == "#":
                while i < n and text[i] != "\n":
                    out[i] = " "
                    i += 1
                continue
            if c in "\"'":
                q = text[i:i + 3]
                trip = q in ('"""', "''''"[:3])
                end = i + (3 if trip else 1)
                term = text[i:i + 3] if trip else c
                while end < n and text[end:end + len(term)] != term:
                    end += 1
                end = min(n, end + len(term))
                for k in range(i, end):
                    if text[k] != "\n":
                        out[k] = " "
                i = end
                continue
            i += 1
            continue
        if text.startswith("/*", i):
            end = text.find("*/", i + 2)
            end = n if end < 0 else end + 2
            for k in range(i, end):
                if text[k] != "\n":
                    out[k] = " "
            i = end
            continue
        if text.startswith("//", i):
            while i < n and text[i] != "\n":
                out[i] = " "
                i += 1
            continue
        if c in "\"'":
            end = i + 1
            while end < n:
                if text[end] == "\\":
                    end += 2
                    continue
                if text[end] == c or text[end] == "\n":
                    break
                end += 1
            end = min(n, end + 1)
            for k in range(i, end):
                if text[k] != "\n":
                    out[k] = " "
            i = end
            continue
        i += 1
    return "".join(out)


# ---------------------------------------------------------------------------
# the header IS the map
# ---------------------------------------------------------------------------
class Map(object):
    def __init__(self, path):
        raw = open(path).read()
        code = strip_noncode(raw, False)
        self.name_of = {}
        self.off_of = {}
        self.op_of = {}
        for m in re.finditer(r"\b(CG_[A-Z0-9_]+)\s*=\s*(0x[0-9a-fA-F]+)", code):
            off = int(m.group(2), 16)
            self.off_of[m.group(1)] = off
            self.name_of.setdefault(off, m.group(1))
        for m in re.finditer(r"#define\s+(WC_CG_OP_[A-Z0-9_]+)\s+(0x[0-9a-fA-F]+)", code):
            self.op_of[m.group(1)] = int(m.group(2), 16)
        for m in re.finditer(r"#define\s+(CG_[A-Z0-9_]+)\s+(CG_[A-Z0-9_]+)\b", code):
            if m.group(2) in self.off_of:
                self.off_of[m.group(1)] = self.off_of[m.group(2)]
        self.bank = {}
        for m in re.finditer(r"#define\s+WC_CG_BANK_(0x[0-9a-f]{2})_BASE\s+"
                             r"(0x[0-9a-fA-F]+)", code):
            self.bank[int(m.group(1), 16)] = int(m.group(2), 16)
        w = re.search(r"#define\s+WC_CG_BANK_WIDTH\s+(\d+)", code)
        self.width = int(w.group(1)) if w else 24
        if not self.bank or not self.off_of:
            sys.exit("regaudit: could not parse %s" % path)
        # Named captured words, e.g. WC_CG_TEX_SAMPLER_GROUP.  Resolved with the
        # same decoder, so the header stays the single definition.  Iterated to a
        # fixpoint because one named word may be defined in terms of another.
        self.named = {}
        bodies = {}
        for m in re.finditer(r"#define\s+(WC_CG_[A-Z0-9_]+)\s+"
                             r"((?:[^\n\\]|\\\n)*)", code):
            if "WC_CG_LOAD" in m.group(2):
                bodies[m.group(1)] = m.group(2)
        while bodies:
            progress = False
            for name in list(bodies):
                refs = set(re.findall(r"\bWC_CG_[A-Z0-9_]+\b", bodies[name]))
                if refs & set(bodies) - {name}:
                    continue                      # a dependency is unresolved
                words, _, _ = decode_terms(bodies.pop(name), self)
                progress = True
                if len(words) == 1:
                    self.named[name] = words[0][0]
            if not progress:
                sys.exit("regaudit: circular WC_CG_* definitions: %s"
                         % ", ".join(sorted(bodies)))

    def base(self, op):
        return self.bank.get(op)

    def regs_of(self, word):
        """The register offsets a bank word loads, or None if it is not one."""
        op = word >> 24
        base = self.base(op)
        if base is None:
            return None
        mask = word & 0x00FFFFFF
        if mask >> self.width:
            return None
        return [base + b for b in range(self.width) if mask & (1 << b)]

    def label(self, off):
        return self.name_of.get(off, "0x%04x" % off)


# ---------------------------------------------------------------------------
# term decoding
# ---------------------------------------------------------------------------
TERM_RE = re.compile(
    r"\b(?:WC_CG_LOAD_RANGE|WC_CG_LOAD|WC_CG_OPCODE)\s*\("
    r"|\b(0x6[1-4][0-9a-fA-F]{6})[uUlL]*\b"
    r"|\b(WC_CG_[A-Z0-9_]+)\b")


def _args(text, open_paren):
    """Split the balanced argument list that starts at text[open_paren] == '('."""
    depth, i, start, out = 0, open_paren, open_paren + 1, []
    while i < len(text):
        c = text[i]
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                out.append(text[start:i])
                return out, i + 1
        elif c == "," and depth == 1:
            out.append(text[start:i])
            start = i + 1
        i += 1
    return None, len(text)


def _offset(expr, m):
    """Resolve an offset (or opcode) argument to an int, or None if it is not
    constant.  Opcode arguments may be spelled by their WC_CG_OP_* name."""
    e = expr.strip()
    if re.fullmatch(r"0[xX][0-9a-fA-F]+|\d+", e):
        return int(e, 0)
    if e in m.off_of:
        return m.off_of[e]
    if e in m.op_of:
        return m.op_of[e]
    return None


def decode_terms(text, m, allow_named=True):
    """Find every bank-word term in `text`.  Returns (terms, dynamic, unknown)
    where terms are (word, span, offsets) with OR-chains already folded."""
    raw = []
    dynamic = []
    unknown = []
    pos = 0
    while True:
        mt = TERM_RE.search(text, pos)
        if not mt:
            break
        if mt.group(1):                                  # raw literal
            word = int(mt.group(1), 16)
            pos = mt.end()
            if word in NOT_A_BANK_LOAD:
                continue
            regs = m.regs_of(word)
            if regs is None:
                unknown.append((word, mt.start()))
                continue
            raw.append([word, mt.start(), mt.end(), regs])
            continue
        if mt.group(2):                                  # named captured word
            name = mt.group(2)
            pos = mt.end()
            if not allow_named:
                continue
            if name in m.named:
                word = m.named[name]
                raw.append([word, mt.start(), mt.end(), m.regs_of(word)])
            continue
        kind = text[mt.start():mt.end() - 1].strip()     # macro call
        args, after = _args(text, mt.end() - 1)
        pos = after
        if args is None:
            continue
        op = _offset(args[0], m)
        base = m.base(op) if op is not None else None
        if base is None:
            if kind == "WC_CG_OPCODE" and op is not None:
                continue                                 # a named non-bank opcode
            unknown.append((None, mt.start()))
            continue
        if kind == "WC_CG_OPCODE":
            raw.append([op << 24, mt.start(), after, []])
            continue
        offs = [_offset(a, m) for a in args[1:]]
        if any(o is None for o in offs):
            dynamic.append((kind, [a.strip() for a in args], mt.start()))
            continue
        if kind == "WC_CG_LOAD":
            bits = [offs[0] - base]
        else:
            bits = list(range(offs[0] - base, offs[1] - base + 1))
        if any(b < 0 or b >= m.width for b in bits):
            unknown.append((None, mt.start()))
            continue
        word = (op << 24) | sum(1 << b for b in bits)
        raw.append([word, mt.start(), after, [base + b for b in bits]])

    # Fold OR-chains: consecutive terms joined only by '|' (plus whitespace,
    # backslash continuations and grouping parens) emit ONE word.
    folded = []
    for t in raw:
        if folded:
            gap = text[folded[-1][2]:t[1]]
            if "|" in gap and re.fullmatch(r"[\s\\|()]*", gap):
                prev = folded[-1]
                if (prev[0] >> 24) == (t[0] >> 24):
                    prev[0] |= t[0]
                    prev[2] = t[2]
                    prev[3] = sorted(set(prev[3]) | set(t[3]))
                    continue
        folded.append(t)
    return [(w, s, regs) for w, s, _e, regs in folded], dynamic, unknown


# ---------------------------------------------------------------------------
def scan(m):
    sites, dynamics, unknowns = [], [], []
    for d in SCAN_DIRS:
        for dirpath, _dirs, files in os.walk(os.path.join(ROOT, d)):
            for f in sorted(files):
                if not f.endswith(SCAN_EXTS) or f in SKIP_BASENAMES:
                    continue
                path = os.path.join(dirpath, f)
                rel = os.path.relpath(path, ROOT)
                try:
                    raw = open(path, encoding="utf-8", errors="replace").read()
                except OSError:
                    continue
                code = strip_noncode(raw, f.endswith(".py"))
                terms, dyn, unk = decode_terms(code, m)
                role = role_for(rel)
                for word, off, regs in terms:
                    sites.append((rel, code.count("\n", 0, off) + 1, role,
                                  word, regs))
                for kind, args, off in dyn:
                    dynamics.append((rel, code.count("\n", 0, off) + 1, role,
                                     kind, args))
                for word, off in unk:
                    unknowns.append((rel, code.count("\n", 0, off) + 1, word))
    sites.sort()
    return sites, sorted(dynamics), sorted(unknowns)


def classify(m, sites, dynamics):
    roles = {}
    words = {}
    for rel, _line, role, word, regs in sites:
        for off in regs:
            roles.setdefault(off, set()).add(role)
            words.setdefault(off, set()).add(word)
    # A dynamic offset expression still proves its base register is reached.
    for rel, _line, role, kind, args in dynamics:
        base = args[1].split("+")[0].strip()
        if base in m.off_of:
            roles.setdefault(m.off_of[base], set()).add(role)

    CLASS = {"GL-CLIENT": "DRIVEN-GL", "GL-MESA": "DRIVEN-GL",
             "KMS-2D": "DRIVEN-2D", "BOOTSTRAP": "BOOTSTRAP-ONLY",
             "VALIDATOR": "VALIDATOR-ONLY", "TEST": "TEST-ONLY"}

    def cls(off):
        r = roles.get(off)
        for role in ROLE_ORDER:
            if r and role in r:
                return CLASS[role]
        return "NEVER"

    return cls, roles, words


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--sites", action="store_true",
                    help="one line per decoded site; a stable refactor oracle")
    ap.add_argument("--unused", action="store_true",
                    help="just the offsets no GL/KMS path reaches")
    args = ap.parse_args()

    m = Map(HEADER)
    sites, dynamics, unknowns = scan(m)
    cls, roles, words = classify(m, sites, dynamics)

    if args.sites:
        for rel, line, role, word, regs in sites:
            print("%s:%d\t%s\t0x%08x\t%s" %
                  (rel, line, role, word,
                   ",".join("0x%04x" % r for r in regs)))
        return 0

    banked = [off for op in sorted(m.bank)
              for off in range(m.bank[op], m.bank[op] + m.width)]
    unused = [o for o in banked if cls(o) in
              ("NEVER", "BOOTSTRAP-ONLY", "TEST-ONLY", "VALIDATOR-ONLY")]

    if args.unused:
        for o in unused:
            print("0x%04x\t%s\t%s" % (o, cls(o), m.label(o)))
        return 0

    print("Cougar bank registers: %d sites decoded in %d files\n"
          % (len(sites), len({s[0] for s in sites})))
    for op in sorted(m.bank):
        base = m.bank[op]
        print("bank 0x%02x  %#06x-%#06x" % (op, base, base + m.width - 1))
        for off in range(base, base + m.width):
            ws = " ".join("0x%08x" % w for w in sorted(words.get(off, ())))
            print("  %#06x  %-22s %-14s %s"
                  % (off, m.label(off), cls(off), ws))
        print("")

    print("---- not reachable from a GL call or the KMS/2D path ----")
    for o in unused:
        print("  %#06x  %-22s %s" % (o, m.label(o), cls(o)))
    print("  (%d of %d banked registers)" % (len(unused), len(banked)))

    if dynamics:
        print("\n---- offsets computed at run time (base register credited) ----")
        for rel, line, role, kind, a in dynamics:
            print("  %s:%d  %s(%s)" % (rel, line, kind, ", ".join(a)))
    if unknowns:
        print("\n---- words in the 0x61-0x64 range that do NOT decode ----")
        for rel, line, word in unknowns:
            print("  %s:%d  %s" % (rel, line,
                                   "0x%08x" % word if word else "(bad macro)"))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
