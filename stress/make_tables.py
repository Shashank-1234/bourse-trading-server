#!/usr/bin/env python3
"""
Print the markdown tables used in before.md / after.md straight from the
result JSON files, so no number in those documents is transcribed by hand.

  python3 stress/make_tables.py before   # tables for the original server
  python3 stress/make_tables.py after    # tables for the uring server + deltas
"""
import json
import sys

R = "stress/results"
flex = json.load(open(f"{R}/flexsc/results.json"))
P = flex["points"]


def pt(cfg, cores, clients):
    for p in P:
        if p["config"] == cfg and p["cores"] == cores and p["clients"] == clients:
            return p
    return None


def f(v, d=1):
    if v is None:
        return "n/a"
    if abs(v) >= 1000:
        return f"{v:,.0f}"
    return f"{v:.{d}f}"


def x(a, b):
    return "n/a" if not a or not b else f"{a / b:.1f}×"


def grid(cfgs, metric, label, digits=0, ratio_to=None):
    clients = sorted({p["clients"] for p in P})
    print(f"| Config | Cores | " + " | ".join(f"{c} client{'s' if c > 1 else ''}" for c in clients) + " |")
    print("|---|---:|" + "---:|" * len(clients))
    for cfg in cfgs:
        for cores in (1, 2, 4):
            row = [pt(cfg, cores, c) for c in clients]
            if not any(row):
                continue
            cells = []
            for c, p in zip(clients, row):
                v = metric(p) if p else None
                cell = f(v, digits)
                if ratio_to and p:
                    base = pt(ratio_to, cores, c)
                    b = metric(base) if base else None
                    if b and v:
                        r = (v / b) if label == "higher" else (b / v)     # >1 means better
                        cell += f" ({r:.1f}× better)" if r >= 1.05 else (f" ({1 / r:.1f}× worse)" if r <= 0.95 else " (same)")
                cells.append(cell)
            print(f"| {cfg} | {cores} | " + " | ".join(cells) + " |")
    print()


def micro():
    rows = flex["micro"]
    sync = {m["call"]: m["ns_per_call"] for m in rows if m["mode"] == "sync"}
    print("| Call | Batch | sync ns | io_uring same-core ns | vs sync | io_uring SQPOLL remote-core ns | vs sync |")
    print("|---|---:|---:|---:|---:|---:|---:|")
    for call in ("null", "send40"):
        for b in (1, 2, 4, 8, 16, 32, 64, 128):
            bt = next(m["ns_per_call"] for m in rows if m["call"] == call and m["mode"] == "batched" and m["batch"] == b)
            sq = next(m["ns_per_call"] for m in rows if m["call"] == call and m["mode"] == "sqpoll" and m["batch"] == b)
            s = sync[call]
            print(f"| {'getppid / NOP' if call == 'null' else '40-byte send'} | {b} | {f(s)} | {f(bt)} | "
                  f"{s / bt:.2f}× | {f(sq)} | {s / sq:.2f}× |")
    print()


def suite_rows(path, tree):
    d = json.load(open(path))
    for r in d["results"][tree]:
        print(f"| {r['name']} | {r['verdict']} | {r['severity'] or ''} | {r['summary'].replace('|', '/')} |")


def depth(path, tree):
    d = json.load(open(path))["perf"][tree]
    print("| Resting orders | STATUS p50 µs | STATUS p99 µs | BUY+CANCEL p50 µs | BUY+CANCEL p99 µs | Build book s |")
    print("|---:|---:|---:|---:|---:|---:|")
    by = {}
    for o in d["depth"]:
        by.setdefault(o["depth"], {})[o["mode"]] = o
    for dep in sorted(by):
        s, pc = by[dep].get("status"), by[dep].get("postcancel")
        print(f"| {dep:,} | {f(s['lat_us']['p50'])} | {f(s['lat_us']['p99'])} | {f(pc['lat_us']['p50'])} | "
              f"{f(pc['lat_us']['p99'])} | {f(s['prefill_s'], 2)} |")
    print()


which = sys.argv[1] if len(sys.argv) > 1 else "before"
base_cfgs = ["sync", "sync+nodelay"]
new_cfgs = ["uring", "uring+sqpoll"]
cfgs = base_cfgs if which == "before" else new_cfgs
ref = None if which == "before" else "sync+nodelay"

print("### Throughput (req/s)\n")
grid(cfgs, lambda p: p["ops_per_s"], "higher", 0, ref)
print("### Mean latency (µs)\n")
grid(cfgs, lambda p: p["lat_us"]["mean"], "lower", 1, ref)
print("### p99 latency (µs)\n")
grid(cfgs, lambda p: p["lat_us"]["p99"], "lower", 1, ref)
print("### Notifications delivered per second\n")
grid(cfgs, lambda p: p["notifs_per_s"], "higher", 0, ref)
print("### Syscalls per request\n")
grid(cfgs, lambda p: p["syscalls_per_req"], "lower", 2, ref)
print("### Context switches per request\n")
grid(cfgs, lambda p: p["ctxsw_per_req"], "lower", 3, ref)
print("### Server CPU per request (µs, user+kernel, all threads)\n")
grid(cfgs, lambda p: p["cpu_us_per_req"], "lower", 1, ref)
print("### Execution-time breakdown at 64 clients (share of the pinned cores)\n")
print("| Config | Cores | User | Kernel | Idle | write/req | read/req | futex/req | io_uring_enter/req | SQEs per enter |")
print("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
for cfg in cfgs:
    for cores in (1, 2, 4):
        p = pt(cfg, cores, 64)
        if p:
            print(f"| {cfg} | {cores} | {p['user_pct']:.0f}% | {p['kernel_pct']:.0f}% | {p['idle_pct']:.0f}% | "
                  f"{f(p['write_per_req'], 2)} | {f(p['read_per_req'], 2)} | {f(p['futex_per_req'], 2)} | "
                  f"{f(p['io_uring_enter_per_req'], 3)} | {f(p['sqes_per_enter'], 1)} |")
print()
if which == "after":
    print("### Per-call cost vs. batch size (FlexSC Fig. 9/10)\n")
    micro()
    print("### Robustness suite (uring)\n")
    print("| Scenario | Verdict | Severity | Result |\n|---|---|---|---|")
    suite_rows(f"{R}/uring/results.json", "uring")
    print("\n### Order-book depth (uring, 4 clients)\n")
    depth(f"{R}/uring/results.json", "uring")
else:
    print("### Robustness suite (original)\n")
    print("| Scenario | Verdict | Severity | Result |\n|---|---|---|---|")
    suite_rows(f"{R}/results.json", "original")
    print("\n### Order-book depth (original, 4 clients, TCP_NODELAY shim)\n")
    depth(f"{R}/perf/results.json", "original")
