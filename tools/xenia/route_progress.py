# How far a run got along the host route: each file the run opened (BOTW360_LOG_FS=1) is looked up in a host run's
# log of the same route, and the furthest host-route time reached is printed with when the run reached it.
# Usage: route_progress.py <run log> [<host route log>] (default host log: work/runs/run14-full/runtime.log)
import os
import re
import sys

OPEN = re.compile(r"^\[\s*([\d.]+)\] FS open (\S+)")


def first_opens(path):
    seen = {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = OPEN.match(line)
            # game content only: the saves are read at boot too
            if m and m.group(2).startswith("/vol/content/") and m.group(2) not in seen:
                seen[m.group(2)] = float(m.group(1))
    return seen


here = os.path.dirname(os.path.abspath(__file__))
host_log = sys.argv[2] if len(sys.argv) > 2 else os.path.join(here, "..", "runs", "run14-full", "runtime.log")
host = first_opens(host_log)
run = first_opens(sys.argv[1])
# landmarks of the host route, for the summary
marks = [(t, p) for p, t in host.items() if re.search(r"/(Event|NavMesh|Map/MainField/[^/]+/[^/]+_Clustering|Voice/[^/]+/Stream_Demo[^/]+)/", p)]
best = None
for p, t in run.items():
    if p in host and (best is None or host[p] > best[0]):
        best = (host[p], t, p)
if not best:
    print("  route: no file of the host route opened")
    sys.exit(0)
print(f"  route: reached the host route's {best[0]:.1f} s ({best[2]}) at {best[1]:.1f} s")
reached = [(t, p) for t, p in sorted(marks) if p in run]
missing = [(t, p) for t, p in sorted(marks) if p not in run and t > best[0]]
for t, p in reached[-4:]:
    print(f"    landmark {t:7.1f} s on the host, {run[p]:7.1f} s here: {p}")
if missing:
    t, p = missing[0]
    print(f"    next landmark {t:7.1f} s on the host: {p}")

# saves the game wrote (a new game's first game_data.sav is the autosave once the shrine hands control to the player)
with open(sys.argv[1], encoding="utf-8", errors="replace") as f:
    saves = [l.strip() for l in f if re.search(r"FS open /vol/save/\S*game_data\.sav \(", l)]
for s in saves[:3]:
    print("    save " + s)
