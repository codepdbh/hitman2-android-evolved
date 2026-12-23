#!/usr/bin/env python3
"""
flag_liveness.py - drop x86 flag updates that nothing can observe, from lifted C.

The lifter writes the six x86 status flags (cf zf sf of pf af) after every add/sub/and/or/xor/inc/dec/cmp/test, as
loads and stores on the CPU struct. Almost all of them are overwritten by the next instruction before any branch
reads them, but the C compiler cannot prove that: the struct is reachable from guest-memory pointers (char-typed
accesses may alias anything), so every store stays, and the register values are reloaded after every memory write.
On a phone that was a large share of the time spent in the renderer's per-vertex loops.

This pass finds, per function, which flags are live after each statement and rewrites a flag-producing helper into a
plain-arithmetic twin (`nf_*`, runtime/h2_flags_nf.h) - or removes the statement, for cmp/test - when none of the flags
it writes can be read before being overwritten.

Soundness rests on being conservative, never on being clever:
  * a statement it cannot fully classify counts as READING every flag, so nothing above it is touched;
  * every way out of the analysed region (return, call, dispatch, computed jump, falling off the end) makes all
    flags live;
  * only two statement shapes are ever rewritten: `<dest> = ...flags_op(c, ...)...;` with exactly one helper call and
    nothing else flag-related on the line, and a bare `flags_sub/flags_logicz(c, ...);` (cmp/test).
Jump targets are the labels of the function; a label's liveness is a property of the code after it, so unknown
predecessors (jump tables) do not matter - they are exits and leave everything live on their side.

    python recomp/flag_liveness.py FILE.c...    prints statistics (and with --write rewrites the files)
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

CF, ZF, SF, OF, PF, AF = 1, 2, 4, 8, 16, 32
ALL = 63
_FIELD = {"cf": CF, "zf": ZF, "sf": SF, "of": OF, "pf": PF, "af": AF}

# helper -> flags it always writes (these are the "kills") and the flags it reads
_WRITES = {
    "flags_add": ALL, "flags_sub": ALL, "flags_logicz": CF | ZF | SF | OF | PF,
    "flags_incs": ZF | SF | OF | PF | AF, "flags_decs": ZF | SF | OF | PF | AF,
    "flags_adc": ALL, "flags_sbb": ALL,
}
_READS = {"flags_adc": CF, "flags_sbb": CF}
_REWRITABLE = {"flags_add": "nf_add", "flags_sub": "nf_sub", "flags_logicz": "nf_logicz",
               "flags_incs": "nf_incs", "flags_decs": "nf_decs"}
# shifts by a constant 1..31 always write these (CF is the last bit out); the count-0 case does not occur
_SHIFT_WRITES = CF | ZF | SF | PF
_SHIFTS = {"op_shl": "nf_shl", "op_shr": "nf_shr", "op_sar": "nf_sar"}

# helpers known to neither read nor depend on the status flags
_NEUTRAL = frozenset("""
rd8 rd16 rd32 wr8 wr16 wr32 rdf32 rdf64 rdf80 wrf32 wrf64 wrf80 rdi16 rdi32 rdi64 wri16 wri32 wri64
push32 pop32 push16 pop16 fpush fpop fst GVA R8L R8H R16 SET8L SET8H SET16 FS_RD32 FS_WR32 FS_RD16 FS_WR16 FS_RD8 FS_WR8
h2_dstep sqrt log2 fabs atan2 ldexp pow sin cos tan h2_round_rc h2_fist32 h2_fist64 h2_fist16
uint8_t uint16_t uint32_t int8_t int16_t int32_t int64_t uint64_t double float
""".split())
_KEYWORDS = frozenset("if while for switch return sizeof else do".split())

_COMMENT = re.compile(r"/\*.*?\*/")
_LABEL = re.compile(r"^(L_[0-9A-Fa-f]+):$")
_IF_GOTO = re.compile(r"^if \((.*)\) goto (L_[0-9A-Fa-f]+);$")
_GOTO = re.compile(r"^goto (L_[0-9A-Fa-f]+);$")
_CALL = re.compile(r"\b([A-Za-z_][A-Za-z_0-9]*)\s*\(")
_FLAGREF = re.compile(r"c->(cf|zf|sf|of|pf|af)\b")
_LITCOUNT = re.compile(r"^(0x[0-9A-Fa-f]+|[0-9]+)u?$")


def _split_args(s: str) -> list[str]:
    """Top-level comma split of a call's argument text."""
    out, depth, cur = [], 0, []
    for ch in s:
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        if ch == "," and depth == 0:
            out.append("".join(cur).strip()); cur = []
        else:
            cur.append(ch)
    out.append("".join(cur).strip())
    return out


def _call_span(code: str, name: str) -> tuple[int, int] | None:
    """(start, end) of the first `name(...)` call in `code`, end exclusive; None if unbalanced."""
    i = code.find(name + "(")
    if i < 0:
        return None
    k, depth = i + len(name) + 1, 1
    while k < len(code) and depth:
        depth += {"(": 1, ")": -1}.get(code[k], 0)
        k += 1
    return (i, k) if depth == 0 else None


def _call_args(code: str, name: str) -> list[str] | None:
    sp = _call_span(code, name)
    return _split_args(code[sp[0] + len(name) + 1:sp[1] - 1]) if sp else None


class _Line:
    __slots__ = ("text", "code", "label", "use", "kill", "succ_labels", "falls", "exit_all", "rewrite", "idx")

    def __init__(self, idx: int, text: str):
        self.idx = idx; self.text = text
        self.code = _COMMENT.sub("", text).strip()
        self.label = None; self.use = 0; self.kill = 0
        self.succ_labels: list[str] = []; self.falls = True; self.exit_all = False; self.rewrite = None


def _classify(ln: _Line) -> None:
    code = ln.code
    if not code or code.startswith("#"):
        return
    m = _LABEL.match(code)
    if m:
        ln.label = m.group(1); return
    m = _IF_GOTO.match(code)
    if m:
        ln.succ_labels = [m.group(2)]; cond = m.group(1)
        for f in _FLAGREF.findall(cond): ln.use |= _FIELD[f]
        if re.search(r"[A-Za-z_]\w*\s*\(", cond):          # a call inside a condition: do not guess
            ln.use = ALL
        return
    m = _GOTO.match(code)
    if m:
        ln.succ_labels = [m.group(1)]; ln.falls = False; return
    if "goto" in code or "switch" in code or "return" in code or "RECOMP_TODO" in code:
        ln.exit_all = True; ln.falls = "return" not in code and "RECOMP_TODO" not in code and "goto" not in code; ln.use = ALL
        return
    for f in _FLAGREF.findall(code):
        ln.use |= _FIELD[f]
    calls = [n for n in _CALL.findall(code) if n not in _KEYWORDS]
    definers = [n for n in calls if n in _WRITES]
    shifts = [n for n in calls if n in _SHIFTS]
    unknown = [n for n in calls if n not in _NEUTRAL and n not in _WRITES and n not in _SHIFTS]
    if "dispatch" in calls or "dispatch_jmp" in calls or any(n.startswith("L_") for n in calls):
        ln.use = ALL; return                                # a call or a tail transfer: callee may read flags
    if unknown:
        ln.use = ALL; return                                # a helper we cannot classify: assume it reads them all
    simple = (not code.startswith(("if", "while", "{", "for", "do")) and "{" not in code and ln.use == 0)
    if len(definers) + len(shifts) > 1 or (definers and shifts):
        ln.use = ALL; return                                # several flag writers on one line: leave alone
    if definers:
        name = definers[0]
        ln.kill = _WRITES[name]; ln.use |= _READS.get(name, 0)
        if simple and name in _REWRITABLE and name not in _READS:
            ln.rewrite = ("def", name)
        elif not simple:
            ln.kill = 0                                     # conditional/looped: may not execute, kills nothing
        return
    if shifts:
        name = shifts[0]
        args = _call_args(code, name)
        if args and len(args) == 4 and _LITCOUNT.match(args[2]) and 1 <= int(args[2].rstrip("u"), 0) <= 31 and simple:
            ln.kill = _SHIFT_WRITES; ln.rewrite = ("shift", name)
        else:
            ln.use = ALL                                    # variable count: flags unchanged when it is zero
        return


def optimize_function(text: str) -> tuple[str, dict]:
    """Rewrite one lifted function; returns (new text, counters)."""
    stats = {"sites": 0, "removed": 0}
    raw = text.split("\n")
    lines = [_Line(i, t) for i, t in enumerate(raw)]
    # the body is everything between the opening and closing brace of the function
    try:
        first = next(i for i, l in enumerate(lines) if l.code == "{")
        last = max(i for i, l in enumerate(lines) if l.code == "}")
    except (StopIteration, ValueError):
        return text, stats
    body = lines[first + 1:last]
    for ln in body:
        _classify(ln)
    where = {ln.label: n for n, ln in enumerate(body) if ln.label}
    n = len(body)
    live_in = [0] * n

    def live_out(k: int) -> int:
        ln = body[k]
        if ln.exit_all and not ln.falls and not ln.succ_labels:
            return ALL
        out = 0
        if ln.exit_all:
            out = ALL
        for lab in ln.succ_labels:
            out |= live_in[where[lab]] if lab in where else ALL
        if ln.falls:
            out |= live_in[k + 1] if k + 1 < n else ALL
        return out

    changed = True
    while changed:
        changed = False
        for k in range(n - 1, -1, -1):
            ln = body[k]
            li = (live_out(k) & ~ln.kill) | ln.use
            if li != live_in[k]:
                live_in[k] = li; changed = True

    for k, ln in enumerate(body):
        if not ln.rewrite:
            continue
        stats["sites"] += 1
        kind, name = ln.rewrite
        if (live_out(k) & ln.kill) != 0:
            continue
        code = raw[ln.idx]
        if kind == "def":
            sp = _call_span(ln.code, name)
            if name in ("flags_sub", "flags_logicz") and sp and sp[0] == 0 and ln.code[sp[1]:] == ";" and ln.code in code:
                raw[ln.idx] = code.replace(ln.code, "; /* flags dead */", 1)      # a cmp/test nobody reads
                stats["removed"] += 1
                continue
            if code.count(name + "(c, ") != 1:
                continue
            raw[ln.idx] = code.replace(name + "(c, ", _REWRITABLE[name] + "(", 1)
        else:                                                # shift by a constant
            if code.count(name + "(c, ") != 1:
                continue
            raw[ln.idx] = code.replace(name + "(c, ", _SHIFTS[name] + "(", 1)
        stats["removed"] += 1
    return "\n".join(raw), stats


_FUNC_START = re.compile(r"^void L_[0-9A-Fa-f]+\(CPU \*c\)\s*$")


def optimize_text(text: str) -> tuple[str, dict]:
    """Apply optimize_function to every function in a generated chunk (or a single function)."""
    total = {"functions": 0, "sites": 0, "removed": 0}
    lines = text.split("\n")
    out: list[str] = []
    i = 0
    while i < len(lines):
        if _FUNC_START.match(lines[i].strip()):
            j = i
            while j < len(lines) and lines[j] != "}":
                j += 1
            body, st = optimize_function("\n".join(lines[i:j + 1]))
            out.append(body)
            total["functions"] += 1; total["sites"] += st["sites"]; total["removed"] += st["removed"]
            i = j + 1
        else:
            out.append(lines[i]); i += 1
    return "\n".join(out), total


def main(argv: list[str]) -> int:
    write = "--write" in argv
    files = [Path(a) for a in argv if not a.startswith("--")]
    tot = {"functions": 0, "sites": 0, "removed": 0}
    for f in files:
        new, st = optimize_text(f.read_text(encoding="utf-8"))
        for k in tot: tot[k] += st[k]
        if write:
            f.write_text(new, encoding="utf-8", newline="\n")
    pct = 100.0 * tot["removed"] / tot["sites"] if tot["sites"] else 0.0
    print(f"{tot['functions']} functions, {tot['sites']} flag-writing statements considered, {tot['removed']} made flag-free ({pct:.0f} %)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
