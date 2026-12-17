"""Checks that U-King follows the PowerPC calling convention closely enough for codegen's locals mode.

Locals mode (codegen.Generator.localize) gives every function its own copy of r0, r11, r12, r14-r31, f0, f9-f31 (with
their paired singles), CTR, XER[CA] and the condition register except bit 6. That is only sound where no value in one
of those registers crosses a call boundary:

  entry   a function reads a volatile local-class register before writing it (a caller passed something there that the
          ABI does not pass: GHS register save/restore helpers take a frame pointer in r11, for example);
  nonvol  a function uses a callee-saved register's incoming value for anything but saving it to memory;
  call    code reads a volatile local-class register after a call before writing it (a callee returned something
          there: a CR flag or a second result in r11/r12).

Runs a forward data-flow pass over the generated C of every function (the same per-instruction text codegen emits)
and prints each hazard with its function. Usage: python -I tools/recomp/abicheck.py <code/U-King.rpx> [report]
"""
import os
import re
import sys
import time

_tools = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path[:] = [p for p in sys.path if os.path.abspath(p or ".") != os.path.dirname(os.path.abspath(__file__))]
sys.path.insert(0, _tools)
from recomp.analyze import Analyzer  # noqa: E402
from recomp.codegen import Generator  # noqa: E402
from recomp.image import Image  # noqa: E402

# register bit numbers: r0-31 -> 0-31, f/ps1 0-31 -> 32-63, cr bits -> 64-95, ctr 96, ca 97
CTR, CA = 96, 97
NAMES = [f"r{n}" for n in range(32)] + [f"f{n}" for n in range(32)] + [f"cr{n}" for n in range(32)] + ["ctr", "ca"]


def bits(xs) -> int:
    v = 0
    for x in xs:
        v |= 1 << x
    return v


VOLATILE_LOCAL = bits([0, 11, 12] + [32 + 0] + [32 + n for n in range(9, 14)]
                      + [64 + b for b in list(range(0, 8)) + list(range(20, 32)) if b != 6] + [CTR, CA])
NONVOL_LOCAL = bits(list(range(14, 32)) + [32 + n for n in range(14, 32)] + [64 + b for b in range(8, 20)])

REG = re.compile(r"c->(r|f|ps1|cr)\[(\d+)\]|c->(ctr|ca)\b")
ASSIGN = re.compile(r"(c->(?:r|f|ps1|cr)\[\d+\]|c->ctr|c->ca)\s*(=(?!=)|\|=|&=|\^=|\+=|-=|--|\+\+)")
CALL = re.compile(r"(?<!return )\bf_[0-9a-f]{8}\(c\)|\brt_call\(c,|\bHLE_CALL\(")
GOTO = re.compile(r"goto L_([0-9a-f]{8});")
STORE = re.compile(r"\b(?:ST(?:8|16|32|64)|st16r_|st32r_)\(")


def regbit(m: re.Match) -> int:
    if m.group(3):
        return CTR if m.group(3) == "ctr" else CA
    k, n = m.group(1), int(m.group(2))
    return n if k == "r" else 32 + n if k in ("f", "ps1") else 64 + n


def split_args(s: str, start: int) -> tuple[list[str], int]:
    depth, args, cur, i = 0, [], [], start
    while i < len(s):
        ch = s[i]
        if ch == "(":
            depth += 1
        elif ch == ")":
            if depth == 0:
                args.append("".join(cur))
                return args, i
            depth -= 1
        elif ch == "," and depth == 0:
            args.append("".join(cur))
            cur = []
            i += 1
            continue
        cur.append(ch)
        i += 1
    return args, i


CALLEE = re.compile(r"\bf_([0-9a-f]{8})\(c\)")
MFCR = "((uint32_t)c->cr[0] << 31) | ((uint32_t)c->cr[1] << 30)"
NORETURN = re.compile(r"\brt_trap\(|\bhle_coreinit__(?:_Exit|OSFatal|OSPanic)\b|\brt_longjmp\(")
INSERT = re.compile(r"c->r\[(\d+)\] = \(rotl32\([^;]*\) & 0x[0-9a-f]+u\) \| \(c->r\[\1\] & 0x[0-9a-f]+u\)")
TEMP_DECL = re.compile(r"\b([a-z]+_)\s*=(?!=)")
TEMP_USE = re.compile(r"\b([a-z]+_)\b(?!\s*=[^=])")


def effects(line: str) -> list[tuple]:
    """Ordered events of one statement line: ('s', mask) saves to memory, ('op', reads, writes) and ('call', target,
    tail) with target a function address or None for an indirect or HLE call."""
    ev: list[tuple] = []
    saves = 0
    for m in STORE.finditer(line):
        args, _ = split_args(line, m.end())
        if len(args) >= 2:
            for r in REG.finditer(args[-1]):
                saves |= 1 << regbit(r)
    m = re.search(r"psq_store\(c, M, ea_, \d, c->gqr\[\d\], (\d+)\)", line)
    if m:
        saves |= 1 << (32 + int(m.group(1)))
    # a block's temporaries (a_, x_, ea_ ...) carry the registers they were read from to where they are used, so a
    # paired-single swap ({ x_ = ps1[n], y_ = f[n]; f[n] = x_; ps1[n] = y_; }) reads f[n] where it writes it
    temps: dict[str, int] = {}
    for stmt in re.split(r";\s*", line):
        if not stmt.strip():
            continue
        writes, rmw = 0, 0
        for m in ASSIGN.finditer(stmt):
            r = REG.match(m.group(1))
            b = 1 << regbit(r)
            if m.group(2) == "=":
                writes |= b
            else:
                rmw |= b
        reads = 0
        lhs_spans = [m.span(1) for m in ASSIGN.finditer(stmt) if m.group(2) == "="]
        for m in REG.finditer(stmt):
            if any(a <= m.start() < b for a, b in lhs_spans):
                continue
            reads |= 1 << regbit(m)
        reads |= rmw
        writes |= rmw
        ins = INSERT.search(stmt)
        if ins:
            # rlwimi into a register whose other bits are garbage, read back masked: GHS's flag idiom. Taken as a
            # full write (the masked read only sees the inserted bits)
            reads &= ~(1 << int(ins.group(1)))
        for t in TEMP_USE.findall(stmt):
            if t in temps:
                reads |= temps[t]
        decl = TEMP_DECL.findall(stmt)
        if decl and not writes:
            for t in decl:
                temps[t] = reads
            continue
        f = re.search(r"set_cr_[suf]\(c, (\d)", stmt)
        if f:
            writes |= bits(64 + 4 * int(f.group(1)) + k for k in range(4))
        if "CR0(" in stmt or "ppc_stwcx(" in stmt:
            writes |= bits(64 + k for k in range(4))
        if "adde_(c," in stmt:
            writes |= 1 << CA
        f = re.search(r"psq_load\(c, M, ea_, \d, c->gqr\[\d\], (\d+)\)", stmt)
        if f:
            writes |= 1 << (32 + int(f.group(1)))
        f = re.search(r"psq_store\(c, M, ea_, \d, c->gqr\[\d\], (\d+)\)", stmt)
        if f:
            reads |= 1 << (32 + int(f.group(1)))
        if MFCR in stmt:
            # mfcr reads all 32 bits: prologues save cr2-cr4 with it, and flag extracts mask the bit they set
            reads &= ~bits(64 + b for b in range(32))
        if reads & saves:
            ev.append(("s", reads & saves))
        if reads & ~saves or writes:
            ev.append(("op", reads & ~saves, writes))
        cm = CALLEE.search(stmt)
        if cm:
            ev.append(("call", int(cm.group(1), 16), stmt.lstrip().startswith("return") or "return" in stmt))
        elif "rt_call(c," in stmt or "HLE_CALL(" in stmt:
            ev.append(("call", None, False))
    return ev


def function_events(gen: Generator, fn):
    labels = set(fn.labels)
    callees: set[str] = set()
    addrs = sorted(fn.insns)
    succ: dict[int, list[int]] = {}
    evs: dict[int, list[tuple]] = {}
    for idx, a in enumerate(addrs):
        code, falls = gen.insn(fn, fn.insns[a], callees, labels)
        text = " ".join(code)
        nxt = addrs[idx + 1] if idx + 1 < len(addrs) else None
        s = [int(t, 16) for t in GOTO.findall(text)]
        if falls:
            if nxt == a + 4 or a + 4 in fn.insns:
                s.append(a + 4)
        succ[a] = [] if NORETURN.search(text) else [t for t in s if t in fn.insns]
        e: list[tuple] = []
        for ln in code:
            e += effects(ln)
        evs[a] = e
    return succ, evs


def may_write(funcs: dict) -> dict[int, int]:
    """Per function: the volatile local-class registers it or anything it calls directly may write (flow-insensitive,
    to a fixpoint over the call graph)."""
    own: dict[int, int] = {}
    calls: dict[int, set[int]] = {}
    for f, (succ, evs) in funcs.items():
        w, cs = 0, set()
        for e in evs.values():
            for ev in e:
                if ev[0] == "op":
                    w |= ev[2]
                elif ev[0] == "call" and ev[1] is not None:
                    cs.add(ev[1])
        own[f] = w & VOLATILE_LOCAL
        calls[f] = cs
    out = dict(own)
    changed = True
    while changed:
        changed = False
        for f in out:
            v = out[f]
            for t in calls[f]:
                v |= out.get(t, 0)
            if v != out[f]:
                out[f] = v
                changed = True
    return out


def check_function(entry: int, succ, evs, writes_of: dict[int, int]) -> list[tuple[int, str, int]]:
    """Hazards (address, kind, register bits). Poison: entry (incoming value, any local class) and call (a value a
    callee may have written). A statement that only updates a poisoned register from itself (a paired-single swap,
    rlwimi into a dead register, x += k) keeps it poisoned and reports nothing; its first other use reports."""
    start_e = VOLATILE_LOCAL | NONVOL_LOCAL
    state: dict[int, tuple[int, int]] = {entry: (start_e, 0)}
    work = [entry]
    hazards: set[tuple[int, str, int]] = set()
    while work:
        a = work.pop()
        pe, pc = state[a]
        for ev in evs[a]:
            kind = ev[0]
            if kind == "op":
                reads, writes = ev[1], ev[2]
                self_upd = reads & writes
                other = reads & ~self_upd
                if self_upd & (pe | pc) and not (other & (pe | pc)) and not (writes & ~self_upd):
                    continue  # poison carried in place
                hit = reads & pe & VOLATILE_LOCAL
                if hit:
                    hazards.add((a, "entry", hit))
                hit = reads & pe & NONVOL_LOCAL
                if hit:
                    hazards.add((a, "nonvol", hit))
                hit = reads & pc
                if hit:
                    hazards.add((a, "call", hit))
                pe &= ~writes
                pc &= ~writes
            elif kind == "s":
                pass  # stores of incoming or callee-written values: saves, harmless in locals mode
            elif kind == "call":
                tgt = ev[1]
                w = VOLATILE_LOCAL if tgt is None else writes_of.get(tgt, VOLATILE_LOCAL)
                pc |= w
                pe &= ~VOLATILE_LOCAL
        for t in succ[a]:
            old = state.get(t)
            new = (pe, pc) if old is None else (old[0] | pe, old[1] | pc)
            if new != old:
                state[t] = new
                work.append(t)
    return sorted(hazards)


def live_in(entry: int, succ, evs, writes_of: dict[int, int], need: dict[int, int]) -> int:
    """The local-class registers whose incoming values the function uses (read before written on some path, not
    just saved), counting what each function it calls or branches to needs at that point (need)."""
    state: dict[int, int] = {entry: VOLATILE_LOCAL | NONVOL_LOCAL}
    work = [entry]
    out = 0
    while work:
        a = work.pop()
        pe = state[a]
        for ev in evs[a]:
            kind = ev[0]
            if kind == "op":
                reads, writes = ev[1], ev[2]
                self_upd = reads & writes
                if self_upd & pe and not (reads & ~self_upd & pe) and not (writes & ~self_upd):
                    continue
                out |= reads & pe
                pe &= ~writes
            elif kind == "call":
                tgt = ev[1]
                if tgt is not None:
                    out |= need.get(tgt, 0) & pe
                pe &= ~VOLATILE_LOCAL
        for t in succ[a]:
            old = state.get(t)
            new = pe if old is None else old | pe
            if new != old:
                state[t] = new
                work.append(t)
    return out


def compute_need(gen: Generator, an, log=print) -> dict[int, int]:
    """Per function, the registers a locals-mode caller has to hand over in the context (codegen need): live-in to a
    fixpoint over the call graph, so a caller that only passes a value through needs it too."""
    t0 = time.time()
    saved = gen.locals, gen.need
    gen.locals, gen.need = True, {}
    funcs = {}
    for n, entry in enumerate(sorted(an.functions)):
        funcs[entry] = function_events(gen, an.functions[entry])
        if n % 50000 == 0:
            log(f"[need] events {n}/{len(an.functions)} ({time.time() - t0:.0f} s)")
    gen.locals, gen.need = saved
    writes_of = may_write(funcs)
    callers: dict[int, set[int]] = {}
    for f, (succ, evs) in funcs.items():
        for e in evs.values():
            for ev in e:
                if ev[0] == "call" and ev[1] is not None:
                    callers.setdefault(ev[1], set()).add(f)
    need: dict[int, int] = {}
    for f in gen.setjmp_fns:  # the guest setjmp stores its caller's r14-r31, f14-f31 into the jump buffer
        need[f] = NONVOL_LOCAL & bits(list(range(14, 32)) + [32 + n for n in range(14, 32)])
    work = sorted(funcs)
    queued = set(work)
    passes = 0
    while work:
        f = work.pop()
        queued.discard(f)
        passes += 1
        if f in gen.helpers or f in gen.setjmp_fns:
            continue
        m = live_in(f, *funcs[f], writes_of, need)
        if m != need.get(f, 0):
            need[f] = m
            for c in callers.get(f, ()):
                if c not in queued:
                    queued.add(c)
                    work.append(c)
    need = {f: m for f, m in need.items() if m}
    log(f"[need] {len(need)} functions take registers from their callers ({passes} visits, {time.time() - t0:.0f} s)")
    return need


def main() -> None:
    rpx = sys.argv[1]
    report = sys.argv[2] if len(sys.argv) > 2 else None
    t0 = time.time()
    img = Image(rpx)
    an = Analyzer(img)
    an.run(progress=False)
    gen = Generator(img, an.entries)
    gen.scan_setjmp(an.functions)
    gen.scan_helpers(an)
    gen.locals = True  # calls to the save/restore helpers come out expanded, as the locals-mode build has them
    print(f"[abicheck] {len(an.functions)} functions analysed in {time.time() - t0:.0f} s", flush=True)
    funcs = {}
    for n, entry in enumerate(sorted(an.functions)):
        funcs[entry] = function_events(gen, an.functions[entry])
        if n % 40000 == 0:
            print(f"[abicheck] events {n}/{len(an.functions)} ({time.time() - t0:.0f} s)", flush=True)
    writes_of = may_write(funcs)
    by_kind: dict[str, list[str]] = {"entry": [], "nonvol": [], "call": []}
    for n, entry in enumerate(sorted(an.functions)):
        if entry in gen.helpers:
            continue  # expanded at every direct call site in locals mode
        for a, kind, m in check_function(entry, *funcs[entry], writes_of):
            regs = ",".join(NAMES[b] for b in range(98) if m >> b & 1)
            by_kind[kind].append(f"f_{entry:08x} @{a:08x} {regs}")
        if n % 20000 == 0:
            print(f"[abicheck] {n}/{len(an.functions)} ({time.time() - t0:.0f} s)", flush=True)
    out = []
    for kind, rows in by_kind.items():
        out.append(f"== {kind}: {len(rows)}")
        out += rows
    text = "\n".join(out) + "\n"
    if report:
        with open(report, "w") as f:
            f.write(text)
    for kind, rows in by_kind.items():
        print(f"[abicheck] {kind}: {len(rows)}", *rows[:25], sep="\n  ")


if __name__ == "__main__":
    main()
