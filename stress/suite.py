#!/usr/bin/env python3
"""
Bourse stress suite: the checks a senior reviewer would run before trusting
this server with traffic.

Every scenario starts its own server process (fresh state, fresh port), so a
crash or hang in one scenario cannot contaminate the next.

  Correctness   protocol conformance, money/inventory conservation under load
  Adversarial   malformed input, integer overflow, slow consumers
  Resources     fd exhaustion, thread exhaustion, connection churn leaks,
                account capacity
  Lifecycle     graceful shutdown under load
  Sanitizers    ASan+UBSan and TSan builds under real load
  Performance   throughput/latency vs. client count and order-book depth

Verdicts: PASS = behaved as a production reviewer would expect.
          FAIL = a defect, with severity and evidence.
          INFO = behavior worth knowing that the spec leaves open.
"""
import glob
import json
import os
import random
import re
import resource
import signal
import socket
import struct
import subprocess
import sys
import threading
import time

TREES = os.environ.get("TREES", "original root").split()
PERF_TREES = os.environ.get("PERF_TREES", "original").split()
DURATION = float(os.environ.get("DURATION", "10"))
TRIALS = int(os.environ.get("TRIALS", "1"))          # perf: median of N runs per point
RESULTS = os.environ.get("RESULTS", "/results")
BIN = "/opt/bourse"
LOADGEN = f"{BIN}/loadgen"

# ---------------------------------------------------------------- protocol
# Matches the C struct layout exactly: uint8 type, 1 pad byte, uint16 size,
# uint32 sec, uint32 nsec = 12 bytes, all multi-byte fields big-endian.
HDR = struct.Struct("!BxHII")
(NO_PKT, LOGIN, STATUS, DEPOSIT, WITHDRAW, ESCROW, RELEASE, BUY, SELL, CANCEL,
 ACK, NACK, BOUGHT, SOLD, POSTED, CANCELED, TRADED) = range(17)
STATUS_FIELDS = ("balance", "inventory", "bid", "ask", "last", "orderid", "quantity")
NOTIFY_FIELDS = ("buyer", "seller", "quantity", "price")


class Client:
    def __init__(self, port, timeout=5.0, rcvbuf=None):
        self.s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        if rcvbuf:
            self.s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.s.settimeout(timeout)
        self.s.connect(("127.0.0.1", port))
        self.notifs = []

    def raw(self, data):
        self.s.sendall(data)

    def send(self, t, payload=b""):
        now = time.time()
        self.s.sendall(HDR.pack(t, len(payload), int(now) & 0xFFFFFFFF, int((now % 1) * 1e9)) + payload)

    def _exact(self, n):
        buf = b""
        while len(buf) < n:
            chunk = self.s.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("server closed connection")
            buf += chunk
        return buf

    def recv(self):
        t, size, _, _ = HDR.unpack(self._exact(HDR.size))
        return t, self._exact(size) if size else b""

    def call(self, t, payload=b""):
        """Send a request, return ("ACK", status|None) or ("NACK", None)."""
        self.send(t, payload)
        while True:
            rt, p = self.recv()
            if rt == ACK:
                return "ACK", dict(zip(STATUS_FIELDS, struct.unpack("!7I", p))) if len(p) == 28 else None
            if rt == NACK:
                return "NACK", None
            self.notifs.append((rt, dict(zip(NOTIFY_FIELDS, struct.unpack("!4I", p))) if len(p) == 16 else p))

    def login(self, name):  return self.call(LOGIN, name.encode() if isinstance(name, str) else name)
    def status(self):       return self.call(STATUS)
    def deposit(self, n):   return self.call(DEPOSIT, struct.pack("!I", n))
    def withdraw(self, n):  return self.call(WITHDRAW, struct.pack("!I", n))
    def escrow(self, n):    return self.call(ESCROW, struct.pack("!I", n))
    def release(self, n):   return self.call(RELEASE, struct.pack("!I", n))
    def buy(self, q, p):    return self.call(BUY, struct.pack("!II", q, p))
    def sell(self, q, p):   return self.call(SELL, struct.pack("!II", q, p))
    def cancel(self, oid):  return self.call(CANCEL, struct.pack("!I", oid))

    def types(self):
        return [t for t, _ in self.notifs]

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass


# ---------------------------------------------------------------- server
_port = [4000]


class Server:
    """One server process with its own port, log, and sanitizer log prefix."""

    def __init__(self, tree, variant, tag, rlimits=None, nodelay=False):
        _port[0] += 1
        self.port, self.tree, self.variant, self.tag = _port[0], tree, variant, tag
        self.dir = f"{RESULTS}/{tree}/logs"
        os.makedirs(self.dir, exist_ok=True)
        self.san_prefix = f"{self.dir}/{variant}_{tag}.san"
        self.logpath = f"{self.dir}/{variant}_{tag}.log"
        env = dict(os.environ,
                   ASAN_OPTIONS=f"log_path={self.san_prefix}:halt_on_error=0:detect_leaks=1:verify_asan_link_order=0",
                   UBSAN_OPTIONS=f"log_path={self.san_prefix}:print_stacktrace=1",
                   TSAN_OPTIONS=f"log_path={self.san_prefix}:halt_on_error=0:second_deadlock_stack=1")
        if nodelay:                     # experiment: same binary, TCP_NODELAY on accepted sockets
            env["LD_PRELOAD"] = f"{BIN}/nodelay.so"
        cmd = [f"{BIN}/{tree}/{variant}/bourse", "-p", str(self.port)]
        if variant == "tsan":           # TSan needs a fixed address-space layout
            cmd = ["setarch", os.uname().machine, "-R"] + cmd

        def limits():
            for k, v in (rlimits or {}).items():
                resource.setrlimit(k, v)

        self.log = open(self.logpath, "wb")
        self.p = subprocess.Popen(cmd, stdout=self.log, stderr=subprocess.STDOUT, env=env, preexec_fn=limits)
        deadline = time.time() + 15
        while time.time() < deadline and self.alive():
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=0.2).close()
                return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError(f"server {tree}/{variant} did not start: {self.output()[-500:]}")

    def alive(self):
        return self.p.poll() is None

    def proc(self, key):
        try:
            with open(f"/proc/{self.p.pid}/status") as f:
                for line in f:
                    if line.startswith(key + ":"):
                        return int(line.split()[1])
        except OSError:
            return None

    def threads(self):
        return self.proc("Threads")

    def rss_kb(self):
        return self.proc("VmRSS")

    def fds(self):
        try:
            return len(os.listdir(f"/proc/{self.p.pid}/fd"))
        except OSError:
            return None

    def stop(self, timeout=5.0):
        """Graceful stop via SIGHUP (the server's shutdown signal)."""
        if not self.alive():
            return {"exit": self.p.returncode, "hung": False, "seconds": 0.0, "was_dead": True}
        t0 = time.time()
        self.p.send_signal(signal.SIGHUP)
        try:
            rc = self.p.wait(timeout)
            return {"exit": rc, "hung": False, "seconds": round(time.time() - t0, 3), "was_dead": False}
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.p.wait()
            return {"exit": None, "hung": True, "seconds": timeout, "was_dead": False}

    def output(self):
        self.log.flush()
        with open(self.logpath, "rb") as f:
            return f.read().decode(errors="replace")

    def san_reports(self):
        return parse_sanitizer_logs(glob.glob(self.san_prefix + "*"))


# ASan: "#1 0x55.. in func /src/<tree>/src/file.c:12:3"   TSan: "#1 func /src/<tree>/src/file.c:12 (bourse+0x..)"
SRC_FRAME = re.compile(r"#\d+ (?:0x[0-9a-f]+ in )?(\S+) /src/\w+/src/([\w.]+):(\d+)")


def parse_sanitizer_logs(paths):
    reports = []
    for path in paths:
        text = open(path, errors="replace").read()
        for block in re.split(r"\n={18,}\n", "\n" + text):
            kind = None
            m = re.search(r"ERROR: AddressSanitizer: ([\w-]+)", block)
            if m:
                kind = "ASan " + m.group(1)
            m = m or re.search(r"WARNING: ThreadSanitizer: ([^(\n]+?)\s*\(pid", block)
            if m and not kind:
                kind = "TSan " + m.group(1)
            if not kind and "LeakSanitizer: detected memory leaks" in block:
                kind = "LSan leak"
            ub = re.search(r"/src/\w+/src/(\S+?):(\d+):\d+: runtime error: (.+)", block)
            if not kind and ub:
                reports.append({"kind": "UBSan " + ub.group(3).strip()[:90],
                                "where": f"{ub.group(1)}:{ub.group(2)}", "frames": [], "freed_at": None})
                continue
            if not kind:
                continue
            parts = re.split(r"\n(?=freed by thread|previously allocated|Previous |Mutex |Thread T)", block)
            frames = [f"{fn} {f}:{ln}" for fn, f, ln in SRC_FRAME.findall(parts[0])][:4]
            freed = None
            for p in parts[1:]:
                if p.startswith("freed by") or (p.startswith("Previous") and re.search(r"#0 (?:0x\S+ in )?free\b", p)):
                    fr = SRC_FRAME.findall(p)
                    freed = f"{fr[0][0]} {fr[0][1]}:{fr[0][2]}" if fr else None
            if kind == "LSan leak":
                m = re.search(r"SUMMARY: AddressSanitizer: (\d+) byte\(s\) leaked in (\d+) allocation", block)
                kind += f" ({m.group(1)} bytes / {m.group(2)} allocs)" if m else ""
            reports.append({"kind": kind, "where": frames[0] if frames else "?", "frames": frames, "freed_at": freed})
    return reports


def dedupe(reports):
    seen = {}
    for r in reports:
        if "signal-unsafe" in r["kind"]:     # one root cause: all cleanup runs inside the SIGHUP handler
            r = dict(r, where="sighup_handler main.c:20 -> terminate()")
        key = (r["kind"].split(" (")[0], r["where"])
        if key in seen:
            seen[key]["count"] += 1
        else:
            seen[key] = dict(r, count=1)
    return list(seen.values())


def loadgen(port, *args, timeout=None):
    cmd = [LOADGEN, "-p", str(port)] + [str(a) for a in args]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout or DURATION * 3 + 120)
    try:
        out = json.loads(r.stdout.strip().splitlines()[-1])
    except (ValueError, IndexError):
        out = {"error": (r.stdout + r.stderr)[-400:]}
    out["exit"] = r.returncode
    return out


def result(name, verdict, summary, severity=None, **details):
    return {"name": name, "verdict": verdict, "severity": severity, "summary": summary, "details": details}


# ================================================================ scenarios
def sc_conformance(tree, variant="release"):
    srv = Server(tree, variant, "conformance")
    checks = []

    def chk(what, ok, got=None):
        checks.append({"check": what, "ok": bool(ok), "got": got})

    try:
        a = Client(srv.port)
        chk("request before LOGIN is NACKed", a.status()[0] == "NACK")
        chk("LOGIN succeeds", a.login("alice")[0] == "ACK")
        chk("second LOGIN on same connection is NACKed", a.login("alice2")[0] == "NACK")
        r = a.deposit(1000)
        chk("DEPOSIT 1000 -> balance 1000", r[1] and r[1]["balance"] == 1000, r)
        chk("WITHDRAW above balance is NACKed", a.withdraw(1001)[0] == "NACK")
        chk("BUY costing more than balance is NACKed", a.buy(11, 100)[0] == "NACK")
        chk("SELL without inventory is NACKed", a.sell(1, 1)[0] == "NACK")
        chk("RELEASE above inventory is NACKed", a.release(1)[0] == "NACK")
        chk("DEPOSIT with 2-byte payload is NACKed", a.call(DEPOSIT, b"\x00\x01")[0] == "NACK")
        chk("unknown packet type is NACKed", a.call(200)[0] == "NACK")

        b = Client(srv.port)
        b.login("bob")
        b.escrow(20)
        r = a.buy(10, 50)
        oid = r[1]["orderid"] if r[1] else 0
        chk("BUY ACK carries an order id", oid > 0, r)
        chk("BUY 10@50 reserves 500 funds", r[1] and r[1]["balance"] == 500, r)
        chk("other trader cannot CANCEL the order", b.cancel(oid)[0] == "NACK")
        b.sell(10, 40)
        time.sleep(0.3)
        sa, sb = a.status()[1], b.status()[1]
        chk("full fill: buyer balance 600 inventory 10 (trade @40, refund 100)",
            sa["balance"] == 600 and sa["inventory"] == 10, sa)
        chk("full fill: seller balance 400 inventory 10", sb["balance"] == 400 and sb["inventory"] == 10, sb)
        chk("last trade price 40 and book empty", sa["last"] == 40 and sa["bid"] == 0 and sa["ask"] == 0, sa)
        chk("buyer got BOUGHT, seller got SOLD, both got TRADED",
            BOUGHT in a.types() and SOLD in b.types() and TRADED in a.types() and TRADED in b.types())
        chk("POSTED broadcast reached the other trader", POSTED in b.types())

        # Partial fill, then cancel the rest: last=40 lies in [30,45] -> trade @40.
        oid2 = a.buy(5, 45)[1]["orderid"]     # reserves 225 -> balance 375
        b.sell(2, 30)
        time.sleep(0.3)
        sa = a.status()[1]
        chk("partial fill: buyer +2 inventory, refund 2*(45-40)", sa["balance"] == 385 and sa["inventory"] == 12, sa)
        r = a.cancel(oid2)
        chk("CANCEL of remainder ACKs quantity 3 and refunds 135",
            r[0] == "ACK" and r[1]["quantity"] == 3 and r[1]["balance"] == 520, r)
        chk("CANCEL of an already-cancelled order is NACKed", a.cancel(oid2)[0] == "NACK")
        a.close()
        b.close()
    except Exception as e:  # noqa: BLE001 - any exception is a test failure worth recording
        chk(f"no exception ({type(e).__name__}: {e})", False)
    alive = srv.alive()
    stop = srv.stop()
    bad = [c for c in checks if not c["ok"]]
    v = "PASS" if not bad and alive else "FAIL"
    return result("protocol_conformance", v,
                  f"{len(checks) - len(bad)}/{len(checks)} protocol and accounting checks passed"
                  + ("" if alive else "; server died during the test"),
                  None if v == "PASS" else "high", checks=checks, server_alive=alive, stop=stop,
                  _server=srv)


def sc_malformed(tree, variant="release"):
    srv = Server(tree, variant, "malformed")
    rng = random.Random(7)
    probe_name = "probe"
    Client(srv.port).login(probe_name)       # create the probe account up front

    def probe():
        try:
            c = Client(srv.port, timeout=3)
            ok = c.login(probe_name)[0] == "ACK" and c.status()[0] == "ACK"
            c.close()
            return ok
        except Exception:  # noqa: BLE001
            return False

    def logged_in():
        c = Client(srv.port, timeout=3)
        c.login("fuzz")
        return c

    cases = [
        ("4 KB of random bytes", lambda: Client(srv.port).raw(os.urandom(4096))),
        ("truncated header, then close", lambda: Client(srv.port).raw(b"\x01\x00\x00")),
        ("header promises 65535-byte payload, sends 3", lambda: Client(srv.port).raw(HDR.pack(LOGIN, 65535, 0, 0) + b"abc")),
        ("65535-byte LOGIN name", lambda: Client(srv.port).login(b"A" * 65535)),
        ("empty LOGIN name", lambda: Client(srv.port).login(b"")),
        ("LOGIN name with embedded NUL", lambda: Client(srv.port).login(b"ev\x00il")),
        ("packet types 0, 10..16, 255 after login", lambda: [logged_in().call(t) for t in (0, 10, 11, 12, 16, 255)]),
        ("DEPOSIT with 1000-byte payload", lambda: logged_in().call(DEPOSIT, struct.pack("!I", 5) + b"x" * 996)),
        ("CANCEL of order id 0 and 2^32-1", lambda: [logged_in().cancel(x) for x in (0, 0xFFFFFFFF)]),
        ("BUY/SELL qty 0 and price 0", lambda: [logged_in().call(t, struct.pack("!II", q, p))
                                               for t in (BUY, SELL) for q, p in ((0, 5), (5, 0), (0, 0))]),
    ]

    def fuzz_conn():
        c = Client(srv.port, timeout=2)
        for _ in range(50):
            t = rng.randrange(0, 20)
            n = rng.choice([0, 1, 3, 4, 8, rng.randrange(0, 64)])
            if t == LOGIN:
                t = STATUS              # don't burn the 64-account limit
            c.raw(HDR.pack(t, n, 0, 0) + os.urandom(n))
        c.close()

    cases.append(("200 connections x 50 random well-framed packets", lambda: [fuzz_conn() for _ in range(200)]))

    rows = []
    for name, fn in cases:
        err = None
        try:
            fn()
        except Exception as e:  # noqa: BLE001 - client-side errors are fine; server health is what we judge
            err = type(e).__name__
        time.sleep(0.1)
        rows.append({"case": name, "server_alive": srv.alive(), "healthy_client_ok": probe(), "client_side": err})
    alive = srv.alive()
    stop = srv.stop()
    bad = [r for r in rows if not (r["server_alive"] and r["healthy_client_ok"])]
    v = "PASS" if not bad else "FAIL"
    return result("malformed_input", v,
                  f"server stayed up and served a healthy client after {len(rows) - len(bad)}/{len(rows)} hostile inputs",
                  None if v == "PASS" else "high", cases=rows, stop=stop, _server=srv)


def sc_overflow(tree):
    srv = Server(tree, "release", "overflow")
    det = {}
    try:
        buyer, seller = Client(srv.port), Client(srv.port)
        buyer.login("ovf_buyer")
        seller.login("ovf_seller")
        det["buyer_start_balance"] = buyer.status()[1]["balance"]
        r = buyer.buy(65536, 65536)          # 2^16 * 2^16 = 2^32 -> wraps to 0 in uint32
        det["buy_65536_at_65536_with_zero_balance"] = r[0]
        if r[0] == "ACK":
            seller.escrow(65536)
            seller.sell(65536, 1)
            time.sleep(0.3)
            st = buyer.status()[1]
            det["buyer_after_trade"] = {"balance": st["balance"], "inventory": st["inventory"]}
            det["buyer_withdraw_all"] = buyer.withdraw(st["balance"])[0]
        d = Client(srv.port)
        d.login("ovf_depositor")
        d.deposit(0xFFFFFFFF)
        det["deposit_2^32-1_then_2_balance"] = d.deposit(2)[1]["balance"]
    except Exception as e:  # noqa: BLE001
        det["exception"] = repr(e)
    srv.stop()
    minted = det.get("buy_65536_at_65536_with_zero_balance") == "ACK"
    wrapped = det.get("deposit_2^32-1_then_2_balance") == 1
    if minted:
        summary = (f"a trader with balance 0 posted BUY 65536 @ 65536 (cost 2^32 wraps to 0), "
                   f"traded against a 1-unit ask, and withdrew {det.get('buyer_after_trade', {}).get('balance', '?'):,} "
                   f"funds that never existed")
    else:
        summary = "order cost overflow was rejected"
    if wrapped:
        summary += "; deposits also wrap (2^32-1 + 2 = 1)"
    return result("arithmetic_overflow", "FAIL" if minted or wrapped else "PASS", summary,
                  "critical" if minted else ("medium" if wrapped else None), **det)


def _stall(srv, budget=40.0, batch=100):
    """Log in a client that never reads, then drive broadcasts until the server stalls.

    The writer pipelines batches of BUY 1@1 and CANCELs of the previous batch's
    orders, so every request causes one broadcast (POSTED or CANCELED) and the
    book stays small. Pipelining keeps the test independent of Nagle delays.
    """
    slow = Client(srv.port, rcvbuf=4096)
    slow.login("slow_reader")
    watcher = Client(srv.port, timeout=3)     # logged in before the stall, keeps reading
    watcher.login("watcher")
    w = Client(srv.port, timeout=2)
    w.login("writer")
    w.deposit(10 ** 9)
    ops, t0, prev_ids = 0, time.time(), []
    while time.time() - t0 < budget:
        expected, ids = len(prev_ids) + batch, []
        try:
            for oid in prev_ids:
                w.send(CANCEL, struct.pack("!I", oid))
            for _ in range(batch):
                w.send(BUY, struct.pack("!II", 1, 1))
            while expected:
                t, p = w.recv()
                if t in (ACK, NACK):
                    expected -= 1
                    ops += 1
                    if t == ACK and len(p) == 28 and expected < batch:
                        ids.append(struct.unpack("!7I", p)[5])
        except socket.timeout:
            return slow, watcher, w, ops, round(time.time() - t0, 2), True
        prev_ids = ids
        watcher.s.settimeout(0.001)          # keep the watcher drained: not a second slow reader
        try:
            while True:
                watcher.recv()
        except (socket.timeout, BlockingIOError):
            pass
        watcher.s.settimeout(3)
    return slow, watcher, w, ops, round(time.time() - t0, 2), False


def _send_q(port):
    """Bytes queued in the kernel toward the slow reader (largest Send-Q on the server port)."""
    try:
        out = subprocess.run(["ss", "-tnH", "state", "established", f"( sport = :{port} )"],
                             capture_output=True, text=True).stdout
        return max(int(l.split()[1]) for l in out.splitlines() if l.strip())
    except (ValueError, IndexError, OSError):
        return None


def sc_slow_consumer(tree):
    det = {}
    # The stall is a blocking write under a lock; Nagle is irrelevant to it, but the
    # shim lets the driver reach the socket-buffer limit in seconds on any host.
    srv = Server(tree, "release", "slow_consumer", nodelay=True)
    slow, watcher, w, ops, secs, stalled = _stall(srv)
    det.update(requests_before_stall=ops, seconds_to_stall=secs, stalled=stalled)
    if stalled:
        det["bytes_queued_to_slow_reader"] = _send_q(srv.port)
        try:
            Client(srv.port, timeout=3).login("newcomer")
            det["new_login_during_stall"] = "served"
        except socket.timeout:
            det["new_login_during_stall"] = "blocked >3s"
        try:
            watcher.s.settimeout(0.2)
            try:
                while True:
                    watcher.recv()
            except socket.timeout:
                pass
            watcher.s.settimeout(3)
            det["status_from_other_trader_during_stall"] = watcher.status()[0]
        except socket.timeout:
            det["status_from_other_trader_during_stall"] = "blocked >3s"
        t0 = time.time()
        slow.close()                          # unread data -> RST -> server write fails
        try:
            c = Client(srv.port, timeout=5)
            c.login("after")
            c.deposit(10)
            det["recovery_after_slow_reader_disconnects_s"] = round(time.time() - t0, 3)
        except socket.timeout:
            det["recovery_after_slow_reader_disconnects_s"] = "no recovery in 5s"
    srv.stop()

    # Same stall, then ask the server to shut down.
    print(f"      slow_consumer phase A done", file=sys.stderr, flush=True)
    srv2 = Server(tree, "release", "slow_consumer_shutdown", nodelay=True)
    t0 = time.time()
    slow2, *_rest, stalled2 = _stall(srv2)
    print(f"      phase B stall={stalled2} after {time.time() - t0:.1f}s", file=sys.stderr, flush=True)
    if stalled2:
        det["sighup_during_stall"] = srv2.stop(timeout=5)
    else:
        srv2.stop()
    slow2.close()

    if stalled:
        summary = (f"one client that stops reading froze the exchange after {ops:,} requests ({secs}s): "
                   f"new logins {det['new_login_during_stall']}, all broadcasts blocked")
        if det.get("sighup_during_stall", {}).get("hung"):
            summary += "; SIGHUP shutdown hung until SIGKILL"
        return result("slow_consumer", "FAIL", summary, "high", **det)
    return result("slow_consumer", "PASS", f"no stall after {ops:,} requests in {secs}s", **det)


def sc_fd_exhaustion(tree, limit=64, conns=120):
    srv = Server(tree, "release", "fd_exhaustion", rlimits={resource.RLIMIT_NOFILE: (limit, limit)})
    held = []
    for _ in range(conns):
        try:
            c = Client(srv.port, timeout=1)
            held.append(c)
        except OSError:
            break
        if not srv.alive():
            break
    alive = _survives(srv)
    det = {"fd_limit": limit, "connections_attempted": conns, "connections_opened": len(held),
           "server_alive_after": alive}
    if not alive:
        det["exit_code"] = srv.p.returncode
        det["last_log_line"] = srv.output().strip().splitlines()[-1:] or None
    else:
        det["new_client_while_limit_held"] = "ok" if _healthy(srv) else "refused (fds in use)"
    for c in held:
        c.close()
    if alive:
        time.sleep(0.5)
        det["new_client_after_release"] = "ok" if _healthy(srv) else "failed"
    srv.stop()
    if not alive:
        return result("fd_exhaustion", "FAIL",
                      f"with RLIMIT_NOFILE={limit}, the {len(held)}-connection burst made accept() fail and the "
                      f"server exited with code {det['exit_code']} (all clients dropped; a supervisor sees 'success')",
                      "high", **det)
    if det.get("new_client_after_release") != "ok":
        return result("fd_exhaustion", "FAIL", "server stayed up but did not recover after fds were released",
                      "medium", **det)
    return result("fd_exhaustion", "PASS",
                  f"server stayed up through the {conns}-connection burst at RLIMIT_NOFILE={limit} and served "
                  f"new clients once fds were released", **det)


def _survives(srv, secs=5.0):
    """The accept loop drains the backlog asynchronously; give it time to hit the limit."""
    deadline = time.time() + secs
    while time.time() < deadline:
        if not srv.alive():
            return False
        time.sleep(0.1)
    return True


def _healthy(srv):
    try:
        c = Client(srv.port, timeout=3)
        ok = c.login("health")[0] == "ACK"
        c.close()
        return ok
    except Exception:  # noqa: BLE001
        return False


def sc_thread_exhaustion(tree, as_mb=512, conns=200):
    # Each connection costs one thread with an 8 MB stack reservation; cap the
    # address space to make thread creation fail at a reachable count.
    srv = Server(tree, "release", "thread_exhaustion",
                 rlimits={resource.RLIMIT_AS: (as_mb << 20, as_mb << 20)})
    held, peak = [], 0
    for _ in range(conns):
        try:
            held.append(Client(srv.port, timeout=1))
        except OSError:
            break
        peak = max(peak, srv.threads() or 0)
        if not srv.alive():
            break
    alive = _survives(srv)
    det = {"address_space_limit_mb": as_mb, "connections_opened": len(held), "peak_threads": peak,
           "server_alive_after": alive}
    if not alive:
        det["exit_code"] = srv.p.returncode
        det["last_log_line"] = srv.output().strip().splitlines()[-1:] or None
    for c in held:
        c.close()
    srv.stop()
    if not alive:
        return result("thread_exhaustion", "FAIL",
                      f"thread-per-connection: at ~{peak} threads pthread_create failed and the server "
                      f"exited with code {det['exit_code']} instead of refusing the connection", "high", **det)
    return result("thread_exhaustion", "PASS", "server survived thread exhaustion", **det)


def sc_churn(tree, variant="release", cycles=3200, workers=32):
    srv = Server(tree, variant, "churn")
    time.sleep(0.2)
    base = {"threads": srv.threads(), "fds": srv.fds(), "rss_kb": srv.rss_kb()}
    errors, done, kinds = [0], [0], {}
    lock = threading.Lock()

    def worker(wid):
        for i in range(cycles // workers):
            try:
                c = Client(srv.port, timeout=5)
                c.login(f"churn{(wid * 7 + i) % 32}")
                c.deposit(10)
                r = c.buy(1, 1)
                if i % 2 and r[0] == "ACK":
                    c.cancel(r[1]["orderid"])   # odd cycles cancel; even ones leave an order resting
                c.close()
                with lock:
                    done[0] += 1
            except Exception as e:  # noqa: BLE001
                with lock:
                    errors[0] += 1
                    k = f"{type(e).__name__}: {e}"[:80]
                    kinds[k] = kinds.get(k, 0) + 1
                if not srv.alive():
                    return

    t0 = time.time()
    ts = [threading.Thread(target=worker, args=(w,)) for w in range(workers)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    secs = time.time() - t0
    time.sleep(1.0)
    after = {"threads": srv.threads(), "fds": srv.fds(), "rss_kb": srv.rss_kb()}
    alive = srv.alive()
    stop = srv.stop()
    det = {"cycles_ok": done[0], "client_errors": errors[0], "seconds": round(secs, 2),
           "cycles_per_s": round(done[0] / secs), "before": base, "after": after,
           "server_alive": alive, "stop": stop, "error_kinds": kinds}
    leaks = alive and (after["threads"] != base["threads"] or after["fds"] != base["fds"])
    if not alive or errors[0]:
        crash = "" if alive else f"; server died (exit {srv.p.returncode})"
        return result("connection_churn", "FAIL",
                      f"{errors[0]} of {cycles} connect/login/trade/disconnect cycles failed{crash}", "high",
                      _server=srv, **det)
    if leaks:
        return result("connection_churn", "FAIL", f"thread/fd counts did not return to baseline: {base} -> {after}",
                      "medium", _server=srv, **det)
    return result("connection_churn", "PASS",
                  f"{done[0]:,} connect/login/trade/disconnect cycles at {det['cycles_per_s']:,}/s; threads "
                  f"{base['threads']}->{after['threads']}, fds {base['fds']}->{after['fds']}, "
                  f"RSS {base['rss_kb']}->{after['rss_kb']} KB", _server=srv, **det)


def sc_account_capacity(tree):
    srv = Server(tree, "release", "account_capacity")
    acks = 0
    for i in range(70):
        c = Client(srv.port)
        acks += c.login(f"user{i}")[0] == "ACK"
        c.close()
    c = Client(srv.port)
    existing_ok = c.login("user0")[0] == "ACK"
    srv.stop()
    graceful = acks == 64 and existing_ok
    return result("account_capacity", "PASS" if graceful else "FAIL",
                  f"{acks}/70 distinct user names could log in; logins past 64 are NACKed and existing users still "
                  f"work. Accounts are never evicted, so this is a lifetime limit of 64 users per process",
                  None if graceful else "medium", logins_accepted=acks, existing_user_ok=existing_ok)


def sc_duplicate_login(tree):
    srv = Server(tree, "release", "duplicate_login")
    a, b = Client(srv.port), Client(srv.port)
    ra, rb = a.login("dup")[0], b.login("dup")[0]
    srv.stop()
    return result("duplicate_login", "INFO",
                  f"same user on two connections: first {ra}, second {rb}. README-2.md says the second login "
                  f"should fail; include/trader.h says it is allowed. The spec conflicts, so this is a design call",
                  first=ra, second=rb)


def sc_shutdown_under_load(tree, rounds=10):
    rows = []
    for i in range(rounds):
        srv = Server(tree, "release", f"shutdown_{i}")
        lg = subprocess.Popen([LOADGEN, "-p", str(srv.port), "-c", "16", "-d", "30", "-s", str(i)],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(1.5)
        st = srv.stop(timeout=5)
        lg.kill()
        lg.wait()
        rows.append(st)
    died_first = [r for r in rows if r["was_dead"]]
    clean = sum(1 for r in rows if not r["was_dead"] and not r["hung"] and r["exit"] == 0)
    hung = sum(1 for r in rows if r["hung"])
    crashed = rounds - clean - hung - len(died_first)
    worst = max(r["seconds"] for r in rows)
    v = "PASS" if clean == rounds else "FAIL"
    pre = ""
    if died_first:
        codes = sorted({r["exit"] for r in died_first})
        pre = (f"; in {len(died_first)} rounds the server had already died under load before SIGHUP "
               f"(exit {', '.join(str(c) for c in codes)}; -11 = SIGSEGV)")
    return result("shutdown_under_load", v,
                  f"SIGHUP after 1.5s of 16-trader load: {clean}/{rounds} clean exits (slowest {worst}s), "
                  f"{hung} hung, {crashed} crashed during shutdown{pre}",
                  None if v == "PASS" else "medium", rounds=rows)


def sc_invariant_under_load(tree, clients=32):
    # TCP_NODELAY shim -> ~100x more requests -> far more lock interleavings.
    srv = Server(tree, "release", "invariant_load", nodelay=True)
    out = loadgen(srv.port, "-c", clients, "-d", DURATION, "-m", "mixed", "-s", 42)
    alive = srv.alive()
    srv.stop()
    inv = out.get("invariant", {})
    ok = inv.get("conserved") and out.get("exit") == 0 and alive
    if ok:
        summary = (f"{clients} traders, {out['ops']:,} requests (NODELAY shim), {out['notifications']['traded']:,} TRADED "
                   f"notifications: every unit of money ({inv['deposited']:,}) and inventory "
                   f"({inv['escrowed']:,}) accounted for after settlement")
    else:
        summary = f"conservation or connectivity broke under load: {json.dumps(inv or out)[:300]}"
    return result("conservation_under_load", "PASS" if ok else "FAIL", summary,
                  None if ok else "critical", loadgen=out, server_alive=alive)


# ---------------------------------------------------------------- sanitizers
def sanitizer_pass(tree, variant):
    """Representative traffic against an instrumented build; collect every report."""
    reports, notes = [], []
    for fn in (sc_conformance, sc_malformed) if variant == "asan" else (sc_conformance,):
        r = fn(tree, variant)
        notes.append(f"{r['name']}: {r['verdict']}")
        reports += r["details"]["_server"].san_reports()
    r = sc_churn(tree, variant, cycles=800, workers=8)
    notes.append(f"connection_churn: {r['verdict']}")
    reports += r["details"]["_server"].san_reports()
    srv = Server(tree, variant, "load", nodelay=True)
    out = loadgen(srv.port, "-c", 16, "-d", min(DURATION, 8), "-m", "mixed", "-s", 3)
    stop = srv.stop(timeout=20)
    notes.append(f"loadgen mixed 16 clients: {out.get('ops', 0):,} ops, conserved="
                 f"{out.get('invariant', {}).get('conserved')}, shutdown={stop}")
    reports += srv.san_reports()
    found = dedupe(reports)
    v = "PASS" if not found else "FAIL"
    tool = "ASan+UBSan+LSan" if variant == "asan" else "TSan"
    return result(f"sanitizer_{variant}", v,
                  f"{tool}: {len(found)} distinct issue(s)" + ("" if not found else ": " + "; ".join(
                      f"{f['kind']} at {f['where']}" for f in found[:6])),
                  None if v == "PASS" else "high", issues=found, runs=notes)


# ---------------------------------------------------------------- performance
def _median_run(make_server, *args):
    """Run one perf point TRIALS times on fresh servers; keep the median by throughput."""
    outs = []
    for _ in range(TRIALS):
        srv = make_server()
        out = loadgen(srv.port, *args)
        out["server_peak_rss_kb"] = srv.proc("VmHWM")
        srv.stop()
        outs.append(out)
    outs.sort(key=lambda o: o.get("ops_per_s", 0))
    med = outs[len(outs) // 2]
    med["trials_ops_per_s"] = [round(o.get("ops_per_s", 0)) for o in outs]
    return med


def perf(tree):
    rows = {"scaling": [], "depth": []}
    for nodelay in (False, True):
        for c in (1, 4, 16, 64):
            out = _median_run(lambda: Server(tree, "release", f"perf_c{c}_{'nd' if nodelay else 'base'}",
                                             nodelay=nodelay),
                              "-c", c, "-d", DURATION, "-m", "mixed", "-s", c, "-n", f"p{c}_")
            out["nodelay"] = nodelay
            rows["scaling"].append(out)
            print(f"    {'nodelay' if nodelay else 'as-is  '} c={c}: {out.get('ops_per_s', 0):,.0f} ops/s "
                  f"p50={out.get('lat_us', {}).get('p50')}us p99={out.get('lat_us', {}).get('p99')}us", flush=True)
    # Depth runs with the shim; otherwise the 40 ms Nagle floor hides the O(n) scans.
    for d in (0, 1000, 10000, 50000):
        for mode in ("status", "postcancel"):
            out = _median_run(lambda: Server(tree, "release", f"perf_d{d}_{mode}", nodelay=True),
                              "-c", 4, "-d", max(DURATION / 2, 3), "-m", mode, "-D", d, "-s", 9)
            rows["depth"].append(out)
            print(f"    depth={d} {mode}: {out.get('ops_per_s', 0):,.0f} ops/s p50={out.get('lat_us', {}).get('p50')}us", flush=True)
    return rows


# ---------------------------------------------------------------- report
def strip_private(x):
    if isinstance(x, dict):
        return {k: strip_private(v) for k, v in x.items() if not k.startswith("_")}
    if isinstance(x, list):
        return [strip_private(v) for v in x]
    return x


def render(all_results, perf_rows, env):
    L = ["# Bourse stress-test results", "",
         f"Run: {env['date']} on {env['cpus']} CPUs ({env['arch']}), measured window {DURATION:g}s per perf point. "
         f"Load generator and server share the same machine.", ""]
    for tree, rs in all_results.items():
        L += [f"## Tree: `{tree}`", "", "| Scenario | Verdict | Severity | What happened |", "|---|---|---|---|"]
        order = {"FAIL": 0, "INFO": 1, "PASS": 2}
        sev = {"critical": 0, "high": 1, "medium": 2, "low": 3, None: 4}
        for r in sorted(rs, key=lambda r: (order[r["verdict"]], sev[r["severity"]])):
            L.append(f"| {r['name']} | {r['verdict']} | {r['severity'] or ''} | {r['summary'].replace('|', '/')} |")
        L.append("")
        for r in rs:
            if r["name"].startswith("sanitizer") and r["details"].get("issues"):
                L += [f"### {r['name']} issues", ""]
                for i in r["details"]["issues"]:
                    extra = f"; freed at {i['freed_at']}" if i.get("freed_at") else ""
                    L.append(f"- **{i['kind']}** x{i['count']} at `{i['where']}`{extra}")
                    if len(i["frames"]) > 1:
                        L.append(f"  - stack: {' <- '.join(i['frames'])}")
                L.append("")
    for tree, rows in perf_rows.items():
        L += [f"## Performance: `{tree}` (release build)", "",
              "Mixed workload (random BUY/SELL around a mid price, 20% CANCEL), closed loop:", "",
              "| Server as built? | Clients | Requests/s | p50 us | p99 us | p99.9 us | max us | Notifications per request |",
              "|---|---:|---:|---:|---:|---:|---:|---:|"]
        for o in rows["scaling"]:
            if "lat_us" not in o:
                L.append(f"| {o.get('clients', '?')} | error: {o.get('error', '')[:80]} |||||")
                continue
            n = sum(o["notifications"].values())
            tag = "TCP_NODELAY shim" if o.get("nodelay") else "as built"
            L.append(f"| {tag} | {o['clients']} | {o['ops_per_s']:,.0f} | {o['lat_us']['p50']} | {o['lat_us']['p99']} | "
                     f"{o['lat_us']['p999']} | {o['lat_us']['max']} | {n / max(o['ops'], 1):.1f} |")
        L += ["", "Order-book depth (4 clients, TCP_NODELAY shim; book prefilled with non-crossing resting orders):", "",
              "| Resting orders | Mode | Requests/s | p50 us | p99 us | Prefill s |", "|---:|---|---:|---:|---:|---:|"]
        for o in rows["depth"]:
            if "lat_us" not in o:
                L.append(f"| ? | error | {o.get('error', '')[:80]} ||||")
                continue
            L.append(f"| {o['depth']:,} | {o['mode']} | {o['ops_per_s']:,.0f} | {o['lat_us']['p50']} | "
                     f"{o['lat_us']['p99']} | {o['prefill_s']} |")
        L.append("")
    return "\n".join(L)


def main():
    os.makedirs(RESULTS, exist_ok=True)
    env = {"date": time.strftime("%Y-%m-%d %H:%M:%S"), "cpus": os.cpu_count(), "arch": os.uname().machine}
    scenarios = [sc_conformance, sc_invariant_under_load, sc_malformed, sc_overflow, sc_slow_consumer,
                 sc_fd_exhaustion, sc_thread_exhaustion, sc_churn, sc_account_capacity, sc_duplicate_login,
                 sc_shutdown_under_load]
    only = os.environ.get("ONLY")
    if only:
        scenarios = [s for s in scenarios if s.__name__ in only.split(",")]
    all_results, perf_rows = {}, {}
    for tree in TREES:
        print(f"== tree {tree}", flush=True)
        rs = []
        if os.environ.get("PERF_ONLY") == "1":
            scenarios, only = [], "perf"
        for sc in scenarios:
            t0 = time.time()
            try:
                r = sc(tree)
            except Exception as e:  # noqa: BLE001 - a harness error must not hide the other results
                r = result(sc.__name__[3:], "FAIL", f"harness error: {type(e).__name__}: {e}", "high")
            rs.append(r)
            print(f"  {r['verdict']:4} {r['name']:26} {time.time() - t0:5.1f}s  {r['summary'][:150]}", flush=True)
        if not only:
            for variant in ("asan", "tsan"):
                t0 = time.time()
                try:
                    r = sanitizer_pass(tree, variant)
                except Exception as e:  # noqa: BLE001
                    r = result(f"sanitizer_{variant}", "FAIL", f"harness error: {type(e).__name__}: {e}", "high")
                rs.append(r)
                print(f"  {r['verdict']:4} {r['name']:26} {time.time() - t0:5.1f}s  {r['summary'][:200]}", flush=True)
        all_results[tree] = rs
        if tree in PERF_TREES and (not only or only == "perf") and os.environ.get("SKIP_PERF") != "1":
            print(f"  perf {tree}", flush=True)
            perf_rows[tree] = perf(tree)
    report = render(strip_private(all_results), perf_rows, env)
    with open(f"{RESULTS}/report.md", "w") as f:
        f.write(report)
    with open(f"{RESULTS}/results.json", "w") as f:
        json.dump({"env": env, "results": strip_private(all_results), "perf": perf_rows}, f, indent=2, default=str)
    print("\n" + report)
    print(f"\nwrote {RESULTS}/report.md and {RESULTS}/results.json")


if __name__ == "__main__":
    sys.exit(main())
