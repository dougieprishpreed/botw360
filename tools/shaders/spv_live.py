"""Peak live SSA values in a spirv-dis listing of one function: a register-pressure estimate for xsc, which gives
each value a register of its own. Constants, types, variables and access chains don't count."""
import re
import sys

lines = open(sys.argv[1], encoding='utf-8').read().splitlines()
body = False
defs, last = {}, {}
kinds = {}
order = []
for ln in lines:
    s = ln.strip()
    if s.startswith('%main = OpFunction') or ' OpFunction ' in s:
        body = True
        continue
    if not body:
        continue
    m = re.match(r'(%\w+) = (Op\w+)(.*)', s)
    toks = re.findall(r'%\w+', s)
    i = len(order)
    order.append(s)
    if m:
        defs[m.group(1)] = i
        kinds[m.group(1)] = m.group(2)
        uses = toks[2:] if len(toks) > 1 else []
        # the result type is toks[1]
    else:
        uses = toks
    for u in uses:
        if u in defs:
            last[u] = i
skip = ('OpAccessChain', 'OpLabel', 'OpLoad')
events = []
for v, d in defs.items():
    if kinds[v] in ('OpAccessChain', 'OpLabel'):
        continue
    if v not in last:
        continue
    events.append((d, 1, v))
    events.append((last[v], -1, v))
events.sort(key=lambda e: (e[0], e[1]))
live = peak = 0
peak_at = 0
for at, delta, v in events:
    live += delta
    if live > peak:
        peak, peak_at = live, at
print('values %d, peak live %d at line %d: %s' % (len(defs), peak, peak_at, order[peak_at][:100]))
# what's live at the peak, by instruction kind
alive = [v for v, d in defs.items() if d <= peak_at and last.get(v, -1) >= peak_at and kinds[v] not in ('OpAccessChain', 'OpLabel')]
from collections import Counter
print(Counter(kinds[v] for v in alive).most_common(12))
