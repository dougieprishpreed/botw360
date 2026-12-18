# Difference of two --guest_profile reports (later minus earlier), with function names from the console ELF.
# Usage: gprof_diff.py <elf> <later.txt> [<earlier.txt>]
import bisect, re, struct, sys


def load_syms(path):
    data = open(path, "rb").read()
    shoff, = struct.unpack_from(">I", data, 0x20)
    shentsize, shnum = struct.unpack_from(">HH", data, 0x2E)
    secs = [struct.unpack_from(">IIIIIIIIII", data, shoff + i * shentsize) for i in range(shnum)]
    fns = []
    for s in secs:
        if s[1] != 2:  # SHT_SYMTAB
            continue
        strtab = secs[s[6]]
        for off in range(s[4], s[4] + s[5], 16):
            name, value, size, info, other, shndx = struct.unpack_from(">IIIBBH", data, off)
            if info & 0xF != 2 or not value:
                continue
            n = data[strtab[4] + name:data.index(b"\0", strtab[4] + name)].decode(errors="replace")
            fns.append((value, size, n))
    fns.sort()
    return fns


def parse(path):
    sec = None
    out = {"self": {}, "lr": {}, "xenia": {}, "threads": {}, "stacks": {}}
    total = 0
    for line in open(path):
        m = re.match(r"(\d+) s: (\d+) samples", line)
        if m:
            total = int(m.group(2))
            continue
        if line.startswith("guest functions (self)"): sec = "self"; continue
        if line.startswith("guest functions with"): sec = "lr"; continue
        if line.startswith("in Xenia"): sec = "xenia"; continue
        if line.startswith("threads"): sec = "threads"; continue
        if line.startswith("stacks"): sec = "stacks"; continue
        if line.startswith("per thread"): sec = None; continue
        m = re.match(r"\s+(\d+)\s+[\d.]+% (.*)", line)
        if m and sec:
            out[sec][m.group(2).strip()] = int(m.group(1))
    return total, out


fns = load_syms(sys.argv[1])
addrs = [f[0] for f in fns]


def name(a):
    i = bisect.bisect_right(addrs, a) - 1
    if i < 0:
        return "?"
    v, s, n = fns[i]
    return f"{n}+0x{a - v:x}" if a != v else n


t1, p1 = parse(sys.argv[2])
t0, p0 = parse(sys.argv[3]) if len(sys.argv) > 3 else (0, {k: {} for k in p1})
total = t1 - t0
print(f"{total} samples")
for sec, title, n in (("threads", "threads", 30), ("self", "guest functions (self)", 40),
                      ("lr", "with LR", 30), ("xenia", "in Xenia, by guest LR", 25), ("stacks", "stacks", 40)):
    d = {k: v - p0[sec].get(k, 0) for k, v in p1[sec].items()}
    print(title + ":")
    for k, v in sorted(d.items(), key=lambda kv: -kv[1])[:n]:
        if v <= 0:
            continue
        if sec == "stacks":
            words = k.split()
            print(f"  {v:8d} {100.0 * v / max(1, total):5.1f}%")
            for i, h in enumerate(words):
                a = int(h, 16)
                tag = "fn" if i == 0 else "lr" if i == 1 else "  "
                print(f"        {tag} {h} {name(a) if a else '(in Xenia)'}")
            continue
        label = k
        for h in re.findall(r"(?:fn|lr) ([0-9A-F]{8})", k):
            label = label.replace(h, f"{h} {name(int(h, 16))}")
        print(f"  {v:8d} {100.0 * v / max(1, total):5.1f}% {label}")

# the per-thread section of the later report, named
lines = open(sys.argv[2]).read().split("per thread:\n")
if len(lines) > 1:
    print("per thread:")
    for line in lines[1].split("threads:\n")[0].splitlines():
        m = re.match(r"(\s+\d+\s+[\d.]+% (?:fn|in Xenia, lr)) ([0-9A-F]{8})$", line)
        print(f"{m.group(1)} {m.group(2)} {name(int(m.group(2), 16))}" if m else line)
