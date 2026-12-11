#!/usr/bin/env python3
# cb_extent.py <dmsh_b version dir> <output tsv>: how far into each uniform slot (cbuf binding) a shader can read, from the translated MSL. A line lists, per shader key, the slots whose
# reads are all proven to stay inside the first <bytes> bytes: `<key>\t<reg>:<bytes> ...` (reg as in the reflection json, bytes a multiple of 16). A slot left out may be read anywhere in its
# binding. Indices are bounded with c1_guard.py's interval arithmetic; any other use of the binding's name (a pointer handed on, a member other than _m0) leaves the slot out.
# `s<reg>` marks a storage slot the shader never writes (unwritten); the host notes GPU writes for every other storage binding (nvn_mtl.m sbw_note).
# The host (nvn_mtl.m cb_ext) reads only that much of a binding when it has to copy one: a uniform block the game updates in part inside a render pass (ubp_get). Breath of the Wild binds
# a 64 KiB block to the vertex stage and updates its first 64 bytes 221 times a frame, while its vertex shaders read at most 544 bytes of it.
# The host loads the table only when its header names its library's chain version and inputs stamp (like c1_full.tsv); dmsh_build.py makes it after each full build
import datetime
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from c1_guard import (ASSIGNMENT, CASTS, UNBOUNDED, Interval, definitions_of, known,  # noqa: E402
                      memo_answer, memo_map, outputs, read_bytes, text_of)
import dmsh_abi as abi   # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools'))
import shader_lib   # noqa: E402

MAX = 65536



# A generated do/while countdown whose carried value is copied to a local
# before every iteration. Only accept this exact shape and only when every
# declaration and write of all four names belongs to identical copies of the
# loop. Unknown mutation, shadowing, pointer escapes and unusual arithmetic
# leave the value unbounded; this table must never understate a shader read.
_COUNTDOWN = re.compile(
    r"\bint\s+(?P<counter>_\d+)\s*=\s*(?P<start>\d{1,10})\s*;\s*"
    r"bool\s+(?P<cond>_\d+)\s*;\s*int\s+(?P<current>_\d+)\s*;\s*"
    r"do\s*\{\s*(?P=current)\s*=\s*(?P=counter)\s*;"
)


def countdown_definitions(source):
    """Proven ranges for the copied iteration variable of simple descending loops."""
    if ('"' in source or "'" in source or '/*' in source or '//' in source or
            re.search(r'^\s*#\s*(?!include\b)', source, re.M)):
        return {}  # Do not parse comments or string literals as code.
    candidates = {}
    for match in _COUNTDOWN.finditer(source):
        counter, start_text, cond, cur = match.groups()
        start = int(start_text)
        if len({counter, cond, cur}) != 3:
            continue
        # Match the loop's outer braces, including any nested if statements.
        pos, depth = match.end(), 1
        while pos < len(source) and depth:
            if source[pos] == '{': depth += 1
            elif source[pos] == '}': depth -= 1
            pos += 1
        if depth:
            continue
        tail = source[match.end():pos - 1]
        tail_pattern = (r"\b" + re.escape(cond) + r"\s*=\s*" + re.escape(cur) +
                        r"\s*<=\s*(\d{1,10})\s*;\s*int\s+(_\d+)\s*=\s*" + re.escape(cur) +
                        r"\s*\+\s*\(\s*-1\s*\)\s*;\s*" + re.escape(counter) + r"\s*=\s*\2\s*;\s*$")
        end = re.search(tail_pattern, tail)
        if not end or not re.match(r"\s*while\s*\(\s*!\s*" + re.escape(cond) + r"\s*\)\s*;", source[pos:]):
            continue
        # All three tail statements must execute together unless the loop
        # exits early. A bare if or continue could skip the exit update.
        body = tail[:end.start()].rstrip()
        if (body and body[-1] not in ';}') or re.search(r"\b(?:continue|goto)\b", body):
            continue
        floor, step = int(end.group(1)), end.group(2)
        if len({counter, cond, cur, step}) != 4 or not (1 <= floor <= start <= (1 << 30)):
            continue
        key = (counter, cond, cur, step, floor, start)
        candidates[key] = candidates.get(key, 0) + 1

    writes = {}
    for m in ASSIGNMENT.finditer(source):
        name = m.group(1) or m.group(2) or m.group(3)
        writes[name] = writes.get(name, 0) + 1
    names = {}
    for counter, cond, cur, step, _, _ in candidates:
        for name in (counter, cond, cur, step):
            names[name] = names.get(name, 0) + 1
    result = {}
    for (counter, cond, cur, step, floor, start), count in candidates.items():
        if any(names[n] != 1 for n in (counter, cond, cur, step)): continue
        if any(writes.get(n, 0) != expected * count for n, expected in
               ((counter, 2), (cond, 1), (cur, 1), (step, 1))): continue
        # Reject shadowing by any type (including floats, user types, and
        # pointer/reference declarations), not only the countdown's type.
        if any(len(re.findall(r"\b[A-Za-z_]\w*(?:\s+|\s*[*&]\s*)" + re.escape(n) + r"\b", source)) != count
               for n in (counter, cond, cur, step)): continue
        # The carried counter, exit flag and step may occur only in the
        # recognized declarations, assignments and loop condition.
        if any(len(re.findall(r"\b" + re.escape(n) + r"\b", source)) != expected * count
               for n, expected in ((counter, 3), (cond, 3), (step, 2))): continue
        # Accept only direct reads in scalar arithmetic declarations, plus
        # the loop's three exact control statements. This rejects reference
        # aliases, calls, macros and unfamiliar syntax instead of trying to
        # enumerate every way a local could be mutated indirectly.
        escaped_cur, escaped_counter, escaped_cond = map(re.escape, (cur, counter, cond))
        pure_expr = r"(?:(?:int|uint|float)\b|[_0-9\s()+\-*/%&|^<>])+"
        allowed = (
            r"\s*int\s+" + escaped_cur + r"\s*;\s*",
            r"\s*" + escaped_cur + r"\s*=\s*" + escaped_counter + r"\s*;\s*",
            r"\s*" + escaped_cond + r"\s*=\s*" + escaped_cur + r"\s*<=\s*" + str(floor) + r"\s*;\s*",
            r"\s*(?:int|uint|float)\s+_\d+\s*=\s*" + pure_expr + r";\s*",
        )
        if any(not any(re.fullmatch(pattern, line) for pattern in allowed)
               for line in source.splitlines() if re.search(r"\b" + escaped_cur + r"\b", line)):
            continue
        result[cur] = ('int', f'clamp(0, {floor}, {start})')
    return result

class CheckedInterval(Interval):
    """Decline arithmetic whose signed 32-bit result might overflow."""

    @staticmethod
    def checked_cast(kind, interval):
        bits = {'short': 16, 'int': 32, 'long': 64}[kind.lstrip('u')]
        unsigned = kind.startswith('u')
        minimum = 0 if unsigned else -(1 << (bits - 1))
        maximum = (1 << (bits if unsigned else bits - 1)) - 1
        lo, hi = interval
        if known(lo, hi) and minimum <= lo <= hi <= maximum:
            return interval
        return (minimum, maximum)

    def variable(self, name):
        value = super().variable(name)
        kind, _ = self.definitions.get(name, (None, None))
        return self.checked_cast(kind, value) if kind in CASTS else value

    @staticmethod
    def call(name, args):
        if name in CASTS and len(args) == 1:
            return CheckedInterval.checked_cast(name, args[0])
        return Interval.call(name, args)

    @staticmethod
    def combine(op, a, b):
        if op in ('<<', '>>') and (b[0] is None or b[1] is None or b[0] < 0 or b[1] >= 32):
            return UNBOUNDED
        if op == '<<' and (a[0] is None or a[0] < 0):
            return UNBOUNDED
        low, high = Interval.combine(op, a, b)
        if op in ('+', '-', '*', '<<') and known(low, high) and (low < -(1 << 31) or high >= (1 << 31)):
            return UNBOUNDED
        return low, high

def extents(source, bindings):
    """{reg: bytes} for the cbuf bindings whose every read is a proven index into _m0"""
    out, definitions = {}, None
    for b in bindings:
        if b.get("kind") != abi.KIND_CBUF or "reg" not in b: continue
        name = b["msl_name"]
        uses = len(re.findall(r"\b" + re.escape(name) + r"\b", source))
        reads = re.findall(r"\(\*spvDescriptorSet0\." + re.escape(name) + r"\)\._m0\[([^\]]+)\]", source)
        declared = len(re.findall(r"\b" + re.escape(name) + r"\s*\[\[id\(", source))   # the argument buffer member
        if uses != len(reads) + declared: continue
        high = -1
        for index in set(reads):
            if definitions is None:
                definitions = definitions_of(source)
                definitions.update(countdown_definitions(source))
            low, top = CheckedInterval(definitions).expression(index)
            if not known(low, top) or low < 0: high = None; break
            high = max(high, top)
        if high is None or 16 * (high + 1) >= MAX: continue
        out[b["reg"]] = 16 * (high + 1)
    return out


WRITE = re.compile(r"\s*(?:=(?!=)|[-+*/%&|^]=|<<=|>>=|\+\+|--)")


def unwritten(source, bindings):
    """The storage slots (sbuf bindings) the shader never writes: every use of the name is (*<set>.<name>)._m0[...] read as a value. A use followed by an assignment, after
    an address-of (atomics take &...), or of any other form (the pointer handed to a function) counts as a write. SPIRV-Cross types every storage buffer Ryujinx emits as
    writable (device, not const device), so the host takes a binding as written unless the table lists it"""
    out = []
    for b in bindings:
        if b.get("kind") != abi.KIND_SBUF or "reg" not in b: continue
        name = "spvDescriptorSet0." + b["msl_name"]; ok = True
        for m in re.finditer(r"\(\*" + re.escape(name) + r"\b", source):
            j = m.end()
            if source[m.start() - 1:m.start()] == "&" or not source.startswith(")._m0[", j): ok = False; break
            j += len(")._m0"); depth = 0
            while j < len(source):   # the index and any further [..] or .member
                c = source[j]
                if c == "[": depth += 1
                elif c == "]": depth -= 1
                elif depth == 0 and not (c == "." or c.isalnum() or c == "_"): break
                j += 1
            if WRITE.match(source, j): ok = False; break
        if ok and len(re.findall(re.escape(name) + r"\b", source)) == len(re.findall(r"\(\*" + re.escape(name) + r"\b", source)):
            out.append(b["reg"])
    return sorted(set(out))


def tokens(reflection, metal):
    """The slots of a table line ("reg:bytes ... s<reg> ...") from a shader's reflection json and its MSL (bytes; None: missing), or "" for no line"""
    if reflection is None: return ""
    try:
        bindings = json.loads(text_of(reflection)).get("bindings") or []
        if not any(b.get("kind") in (abi.KIND_CBUF, abi.KIND_SBUF) for b in bindings): return ""
        if metal is None: return ""
        source = text_of(metal)
    except ValueError:
        return ""
    return " ".join([f"{r}:{n}" for r, n in sorted(extents(source, bindings).items())] + [f"s{r}" for r in unwritten(source, bindings)])


def memo_row(path):   # (memo digest, answer, the table line or None) for one shader's reflection json: c1_guard.py memo_map's worker
    reflection, metal = read_bytes(path), read_bytes(path[:-5] + ".metal")
    digest, answer = memo_answer((reflection, metal), lambda: tokens(reflection, metal) or "-")
    return digest, answer, os.path.basename(path)[:-len("_b.json")] + "\t" + answer if answer != "-" else None


def row(path):
    """The table line for one shader's reflection json, or None"""
    return memo_row(path)[2]


def main():
    if len(sys.argv) != 3:
        raise SystemExit(f"usage: {sys.argv[0]} <dmsh_b version dir> <output tsv>")
    lib, output = map(os.path.abspath, sys.argv[1:])
    version_dir = str(shader_lib.view(lib))   # its folder or its one file, read in place
    paths = [os.path.join(version_dir, n) for n in outputs(version_dir, "json") if n.endswith("_b.json")]
    rows = [r for r in memo_map("cb_extent", memo_row, paths) if r]
    slots, ro = sum(r.count(":") for r in rows), sum(len(re.findall(r"\bs\d+", r.split("\t", 1)[1])) for r in rows)
    os.makedirs(os.path.dirname(output), exist_ok=True)
    with open(output, "w", encoding="utf-8", newline="") as stream:
        stamp = datetime.datetime.now().astimezone().isoformat(timespec="seconds")
        stream.write(f"{shader_lib.table_head(lib)} {stamp}\n")   # the library's chain version and the profile inputs it was built from
        stream.write("# shader key, then reg:bytes for each uniform slot whose reads stay inside its first bytes, and s<reg> for each storage slot it never writes (cb_extent.py)\n")
        for line in rows: stream.write(line + "\n")
    print(f"bounded uniform reads: {slots} slots; storage slots never written: {ro}; {len(rows)} shaders")


if __name__ == "__main__":
    main()
