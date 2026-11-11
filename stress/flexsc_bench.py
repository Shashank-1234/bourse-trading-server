#!/usr/bin/env python3
"""
FlexSC-style before/after benchmark for the Bourse server.

Reproduces the metric set of Soares & Stumm, "FlexSC: Flexible System Call
Scheduling with Exception-Less System Calls" (OSDI 2010) on this server:

  Fig 9/10   cost per call vs. batch size, same core and remote core
             (syscall_bench: getppid vs IORING_OP_NOP; 40-byte write vs SEND)
  Fig 11/14  throughput vs. concurrent clients on 1, 2 and 4 cores
  Fig 13/15  latency (mean, plus p50/p99/p99.9) at each point
  Fig 12     execution-time breakdown: user / kernel / idle
  Table 2    work per syscall -> here: requests per syscall, syscalls per
             request, by syscall type; context switches per request
  Table 4/5  user & kernel IPC and L1d / L1i / LLC / dTLB / iTLB / branch MPKI
             (collected only where the CPU's PMU is exposed; the Apple
             Virtualization VM used here does not expose one)
  Fig 16     batch-size sensitivity -> SQEs per io_uring_enter (server stats)

Server configurations:
  sync          original tree, as built (thread per connection, blocking I/O)
  sync+nodelay  same binary with TCP_NODELAY (removes the Nagle artifact, so
                the remaining gap is the syscall architecture)
  uring         uring tree, one event loop, batched submission
  uring+sqpoll  uring tree, SQPOLL kernel thread pinned to its own core
                (exception-less submission + core specialization)

Env: TRIALS (3), DURATION (6 s), CORES ("1 2 4"), CLIENTS ("1 4 16 64"),
     CONFIGS (all), RESULTS (/results), LOADGEN_CPUS ("4-7").
"""
import json
import os
import re
import signal
import socket
import statistics
import subprocess
import sys
import time

BIN = "/opt/bourse"
RESULTS = os.environ.get("RESULTS", "/results") + "/flexsc"
TRIALS = int(os.environ.get("TRIALS", "3"))
DURATION = float(os.environ.get("DURATION", "6"))
CORES = [int(c) for c in os.environ.get("CORES", "1 2 4").split()]
CLIENTS = [int(c) for c in os.environ.get("CLIENTS", "1 4 16 64").split()]
CONFIGS = os.environ.get("CONFIGS", "sync sync+nodelay uring uring+sqpoll").split()
LOADGEN_CPUS = os.environ.get("LOADGEN_CPUS", "4-7")
TICK = os.sysconf("SC_CLK_TCK")

SW_EVENTS = ["raw_syscalls:sys_enter", "syscalls:sys_enter_io_uring_enter", "syscalls:sys_enter_write",
             "syscalls:sys_enter_read", "syscalls:sys_enter_futex", "context-switches", "cpu-migrations",
             "task-clock", "page-faults"]
HW_BASE = ["cycles", "instructions", "L1-dcache-load-misses", "L1-icache-load-misses", "LLC-load-misses",
           "dTLB-load-misses", "iTLB-load-misses", "branch-misses"]
HW_EVENTS = [f"{e}:{m}" for e in HW_BASE for m in ("u", "k")]

_port = [5000]


def ensure_tracefs():
    if not os.path.ismount("/sys/kernel/tracing"):
        subprocess.run(["mount", "-t", "tracefs", "nodev", "/sys/kernel/tracing"], capture_output=True)


def cpus(n):
    return "0" if n == 1 else f"0-{n - 1}"


def server_cmd(cfg, cores, port):
    env = dict(os.environ)
    if cfg.startswith("sync"):
        cmd = [f"{BIN}/original/release/bourse", "-p", str(port)]
        if cfg == "sync+nodelay":
            env["LD_PRELOAD"] = f"{BIN}/nodelay.so"
    elif cfg == "uring":
        cmd = [f"{BIN}/uring/release/bourse", "-p", str(port), "-L", "0"]
    else:  # uring+sqpoll: loop on core 0, kernel SQ thread on the last core of the set
        cmd = [f"{BIN}/uring/release/bourse", "-p", str(port), "-s", "-L", "0", "-C", str(cores - 1)]
    return ["taskset", "-c", cpus(cores)] + cmd, env


def proc_times(pid):
    with open(f"/proc/{pid}/stat") as f:
        fields = f.read().rsplit(")", 1)[1].split()
    return int(fields[11]) / TICK, int(fields[12]) / TICK        # utime, stime (all threads)


def parse_perf(path):
    out = {}
    try:
        for line in open(path):
            parts = line.strip().split(",")
            if len(parts) < 3 or line.startswith("#"):
                continue
            val, ev = parts[0], parts[2]
            out[ev] = None if val.startswith("<") else float(val)
    except OSError:
        pass
    return out


def run_point(cfg, cores, clients, trial):
    _port[0] += 1
    port = _port[0]
    cmd, env = server_cmd(cfg, cores, port)
    log = open(f"{RESULTS}/logs/{cfg}_c{cores}_n{clients}_t{trial}.log", "w+")
    srv = subprocess.Popen(cmd, env=env, stdout=log, stderr=subprocess.STDOUT)
    for _ in range(200):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
            break
        except OSError:
            time.sleep(0.05)
    lg = subprocess.Popen(["taskset", "-c", LOADGEN_CPUS, f"{BIN}/loadgen", "-p", str(port), "-c", str(clients),
                           "-d", str(DURATION), "-m", "mixed", "-s", str(trial + 1), "-n", f"n{clients}_"],
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    perf_path = f"{RESULTS}/logs/perf_{cfg}_c{cores}_n{clients}_t{trial}.csv"
    perf = t0 = None
    for line in lg.stderr:
        if line.strip() == "GO":
            t0 = (time.time(), *proc_times(srv.pid))
            perf = subprocess.Popen(["perf", "stat", "-x,", "-o", perf_path, "-e",
                                     ",".join(SW_EVENTS + HW_EVENTS), "-p", str(srv.pid)],
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        elif line.strip() == "END":
            t1 = (time.time(), *proc_times(srv.pid))
            if perf:
                perf.send_signal(signal.SIGINT)
                perf.wait()
            break
    out = json.loads(lg.stdout.read().strip().splitlines()[-1])
    lg.wait()
    srv.send_signal(signal.SIGHUP)
    try:
        srv.wait(10)
    except subprocess.TimeoutExpired:
        srv.kill()
        srv.wait()
    log.seek(0)
    stats = re.search(r"sqes_per_enter=([\d.]+) cqes_per_loop=([\d.]+)", log.read())

    p = parse_perf(perf_path)
    wall = t1[0] - t0[0]
    du, ds = t1[1] - t0[1], t1[2] - t0[2]
    perf_secs = (p.get("task-clock") or 0) and wall           # perf window ~= GO..END window
    reqs = out["ops_per_s"] * wall
    notifs = sum(out["notifications"].values())

    def per_req(ev):
        v = p.get(ev)
        return None if v is None or not reqs else v / reqs

    def ratio(a, b):
        return None if a is None or not b else a / b

    hw = {}
    for m in ("u", "k"):
        ins = p.get(f"instructions:{m}")
        hw[f"ipc_{m}"] = ratio(ins, p.get(f"cycles:{m}"))
        for e in HW_BASE[2:]:
            v = p.get(f"{e}:{m}")
            hw[f"{e}_mpki_{m}"] = None if v is None or not ins else 1000 * v / ins
    return {
        "config": cfg, "cores": cores, "clients": clients, "trial": trial,
        "ops_per_s": out["ops_per_s"], "lat_us": out["lat_us"],
        "notifs_per_s": notifs / out["duration_s"],
        "conserved": out.get("invariant", {}).get("conserved"), "lost": out["lost_connection"],
        "user_pct": 100 * du / (wall * cores), "kernel_pct": 100 * ds / (wall * cores),
        "idle_pct": max(0.0, 100 - 100 * (du + ds) / (wall * cores)),
        "cpu_us_per_req": 1e6 * (du + ds) / reqs if reqs else None,
        "syscalls_per_req": per_req("raw_syscalls:sys_enter"),
        "io_uring_enter_per_req": per_req("syscalls:sys_enter_io_uring_enter"),
        "write_per_req": per_req("syscalls:sys_enter_write"),
        "read_per_req": per_req("syscalls:sys_enter_read"),
        "futex_per_req": per_req("syscalls:sys_enter_futex"),
        "ctxsw_per_req": per_req("context-switches"),
        "migrations_per_s": ratio(p.get("cpu-migrations"), wall),
        "sqes_per_enter": float(stats.group(1)) if stats else None,
        "hw": hw, "hw_supported": p.get("instructions:u") is not None,
        "perf_ok": perf_secs is not None,
    }


def median_point(rows):
    rows = sorted(rows, key=lambda r: r["ops_per_s"])
    med = dict(rows[len(rows) // 2])
    med["trials_ops_per_s"] = [round(r["ops_per_s"]) for r in rows]
    return med


def microbench():
    runs = []
    for _ in range(TRIALS):
        r = subprocess.run(["taskset", "-c", "0-3", f"{BIN}/syscall_bench", "-c", "0", "-k", "1", "-r", "2",
                            "-n", "200000"], capture_output=True, text=True, timeout=600)
        runs.append([json.loads(l) for l in r.stdout.splitlines() if l.startswith("{")])
    merged = []
    for i, row in enumerate(runs[0]):
        vals = sorted(run[i]["ns_per_call"] for run in runs if i < len(run))
        merged.append(dict(row, ns_per_call=statistics.median(vals), trials=vals))
    return merged


def fmt(v, digits=1, pct=False):
    if v is None:
        return "n/a"
    if pct:
        return f"{v:.0f}%"
    if abs(v) >= 1000:
        return f"{v:,.0f}"
    return f"{v:.{digits}f}"


def render(points, micro, env):
    L = [f"# FlexSC-style benchmark results", "",
         f"{env['date']}, {env['cpus']} vCPUs ({env['arch']}), median of {TRIALS} trials, {DURATION:g}s windows. "
         f"Server pinned to cores 0..k-1, load generator to {LOADGEN_CPUS}. "
         f"Hardware counters: {'available' if any(p['hw_supported'] for p in points) else 'not exposed by this VM'}.",
         "", "## Per-call cost vs. batch size (FlexSC Fig. 9/10)", "",
         "| Call | Mode | Batch | ns per call |", "|---|---|---:|---:|"]
    for m in micro:
        L.append(f"| {m['call']} | {m['mode']} | {m['batch']} | {fmt(m['ns_per_call'])} |")
    L += ["", "## Server grid", "",
          "| Config | Cores | Clients | Req/s | Mean us | p50 us | p99 us | p99.9 us | Syscalls/req | "
          "write/req | read/req | futex/req | io_uring_enter/req | Ctx sw/req | CPU us/req | User | Kernel | Idle | "
          "SQEs/enter |",
          "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for p in points:
        l = p["lat_us"]
        L.append(f"| {p['config']} | {p['cores']} | {p['clients']} | {fmt(p['ops_per_s'], 0)} | {fmt(l['mean'])} | "
                 f"{fmt(l['p50'])} | {fmt(l['p99'])} | {fmt(l['p999'])} | {fmt(p['syscalls_per_req'], 2)} | "
                 f"{fmt(p['write_per_req'], 2)} | {fmt(p['read_per_req'], 2)} | {fmt(p['futex_per_req'], 2)} | "
                 f"{fmt(p['io_uring_enter_per_req'], 3)} | {fmt(p['ctxsw_per_req'], 3)} | {fmt(p['cpu_us_per_req'])} | "
                 f"{fmt(p['user_pct'], pct=True)} | {fmt(p['kernel_pct'], pct=True)} | {fmt(p['idle_pct'], pct=True)} | "
                 f"{fmt(p['sqes_per_enter'])} |")
    if any(p["hw_supported"] for p in points):
        L += ["", "## Micro-architectural breakdown (FlexSC Table 4/5)", "",
              "| Config | Cores | Clients | IPC u | IPC k | L1d u | L1d k | L1i u | L1i k | LLC u | LLC k | dTLB u | "
              "dTLB k | iTLB u | iTLB k | Branch u | Branch k |", "|---|" + "---:|" * 16]
        for p in points:
            h = p["hw"]
            cells = [h["ipc_u"], h["ipc_k"]] + [h[f"{e}_mpki_{m}"] for e in HW_BASE[2:] for m in ("u", "k")]
            L.append(f"| {p['config']} | {p['cores']} | {p['clients']} | " + " | ".join(fmt(c, 2) for c in cells) + " |")
    return "\n".join(L) + "\n"


def main():
    os.makedirs(f"{RESULTS}/logs", exist_ok=True)
    ensure_tracefs()
    env = {"date": time.strftime("%Y-%m-%d %H:%M:%S"), "cpus": os.cpu_count(), "arch": os.uname().machine,
           "kernel": os.uname().release}
    print("microbenchmark (syscall_bench)", flush=True)
    micro = microbench()
    for m in micro:
        print(f"  {m['call']:6} {m['mode']:8} batch={m['batch']:3} {m['ns_per_call']:8.1f} ns", flush=True)
    points = []
    for cores in CORES:
        for cfg in CONFIGS:
            if cfg == "uring+sqpoll" and cores < 2:
                continue        # SQPOLL needs a second core to specialize
            for clients in CLIENTS:
                rows = [run_point(cfg, cores, clients, t) for t in range(TRIALS)]
                p = median_point(rows)
                points.append(p)
                print(f"  {cfg:13} cores={cores} clients={clients:2}: {p['ops_per_s']:9,.0f} req/s "
                      f"mean={p['lat_us']['mean']:9.1f}us syscalls/req={fmt(p['syscalls_per_req'], 2):>6} "
                      f"cpu/req={fmt(p['cpu_us_per_req'])}us conserved={p['conserved']} trials={p['trials_ops_per_s']}",
                      flush=True)
    with open(f"{RESULTS}/results.json", "w") as f:
        json.dump({"env": env, "micro": micro, "points": points}, f, indent=2)
    md = render(points, micro, env)
    with open(f"{RESULTS}/report.md", "w") as f:
        f.write(md)
    print(f"\nwrote {RESULTS}/report.md and results.json")


if __name__ == "__main__":
    sys.exit(main())
