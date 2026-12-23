#!/usr/bin/env python3
"""Run the inbound and outbound QP sweeps and write one JSON line per trial.

Run on the hub node. inbound: all peers write to the hub. outbound: the hub
writes to all peers. Total QPs, threads and window are the same in both.
"""
import argparse
import json
import random
import shlex
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
BINARY = HERE / "build" / "qp_scale"
REMOTE = "/tmp/qp_scale"
SSH_OPTS = ["-o", "BatchMode=yes", "-o", "ConnectTimeout=5"]

# Nonzero change in any of these means the point measures loss or recovery.
LOSS = ["out_of_sequence", "packet_seq_err", "local_ack_timeout_err", "implied_nak_seq_err",
        "duplicate_request", "rnr_nak_retry_err", "roce_adp_retrans", "roce_slow_restart",
        "rx_icrc_encapsulated"]
# Congestion control was active: rates may have been throttled.
CONGESTION = ["rp_cnp_handled", "np_cnp_sent", "np_ecn_marked_roce_packets"]


def ints(s):
    return [int(x) for x in s.split(",")]


def is_local(node):
    return node in ("localhost", socket.gethostname(), socket.gethostname().split(".")[0])


def start(node, args, timeout):
    """Start qp_scale on a node. `timeout` also bounds it if ssh goes away."""
    cmd = ["timeout", str(timeout), str(BINARY) if is_local(node) else REMOTE, *map(str, args)]
    if not is_local(node):
        cmd = ["ssh", *SSH_OPTS, node, shlex.join(cmd)]
    # Files, not pipes: nothing can block on a full pipe.
    out, err = tempfile.TemporaryFile("w+"), tempfile.TemporaryFile("w+")
    p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=out, stderr=err)
    p.node, p.out, p.err = node, out, err
    return p


def finish(procs, timeout):
    """Wait for all processes. After the first failure, stop the others."""
    deadline = time.time() + timeout + 10
    while any(p.poll() is None for p in procs):
        if any(p.poll() for p in procs) or time.time() > deadline:
            time.sleep(0.5)  # let the peers notice and report their own error
            for p in procs:
                if p.poll() is None:
                    p.terminate()
            break
        time.sleep(0.05)
    outs, errors = [], []
    for p in procs:
        p.wait()
        p.out.seek(0), p.err.seek(0)
        outs.append(p.out.read())
        if p.returncode:
            errors.append(f"{p.node} (exit {p.returncode}): {p.err.read().strip()}")
    if errors:
        raise RuntimeError("; ".join(errors))
    return [json.loads(o) for o in outs]


def trial(a, direction, qps, size):
    n = len(a.peers)
    common = ["--dev", a.dev]
    load = ["--size", size, "--op", a.op, "--pattern", a.pattern,
            "--warmup", a.warmup, "--duration", a.duration]
    timeout = int(a.warmup + a.duration + 30 + qps / 100)
    if direction == "inbound":
        procs = [start(a.hub, ["--role", "target", "--clients", n, "--port", a.port, *common],
                       timeout)]
        procs += [start(p, ["--role", "initiator", "--targets", f"{a.hub_ip}:{a.port}",
                            "--qps", qps // n, "--threads", a.threads // n,
                            "--window", a.window // n, *load, *common], timeout)
                  for p in a.peers]
    else:
        procs = [start(p, ["--role", "target", "--clients", 1, "--port", a.port + i, *common],
                       timeout) for i, p in enumerate(a.peers)]
        targets = ",".join(f"{ip}:{a.port + i}" for i, ip in enumerate(a.peer_ips))
        procs += [start(a.hub, ["--role", "initiator", "--targets", targets, "--qps", qps,
                                "--threads", a.threads, "--window", a.window, *load, *common],
                        timeout)]
    res = finish(procs, timeout)
    ini = [r for r in res if r["role"] == "initiator"]
    total = {}
    for r in res:
        for k, v in r["counters"].items():
            total[k] = total.get(k, 0) + v
    return {
        "mops": sum(r["mops"] for r in ini),
        "gbps": sum(r["gbps"] for r in ini),
        # Worst initiator; percentiles of separate histograms cannot be merged.
        "p50_us": max(r["p50_us"] for r in ini),
        "p99_us": max(r["p99_us"] for r in ini),
        "p999_us": max(r["p999_us"] for r in ini),
        "loss": {k: total[k] for k in LOSS if total.get(k)},
        "congestion": {k: total[k] for k in CONGESTION if total.get(k)},
        "raw": res,
    }


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--hub", default="node0", help="must be this node")
    p.add_argument("--peers", default="node1,node2,node3")
    p.add_argument("--dev", default="mlx5_0")
    p.add_argument("--directions", default="inbound,outbound")
    p.add_argument("--qps", type=ints, default=ints("24,48,96,192,384,768,1536,3072,6144,12288"),
                   help="total QPs at the hub; multiples of the number of peers")
    p.add_argument("--sizes", type=ints, default=ints("64,1024,4096"))
    p.add_argument("--threads", type=int, default=24, help="total, over all initiators")
    p.add_argument("--window", type=int, default=384, help="total outstanding operations")
    p.add_argument("--op", choices=["write", "read"], default="write")
    p.add_argument("--pattern", choices=["rr", "rand"], default="rr")
    p.add_argument("--trials", type=int, default=3)
    p.add_argument("--warmup", type=float, default=0.5)
    p.add_argument("--duration", type=float, default=2)
    p.add_argument("--port", type=int, default=18515)
    p.add_argument("--out", type=Path, help="default: results/<time>.jsonl")
    a = p.parse_args()
    a.peers, a.directions = a.peers.split(","), a.directions.split(",")
    n = len(a.peers)

    if not is_local(a.hub):
        p.error("run this on the hub node")
    if set(a.directions) - {"inbound", "outbound"}:
        p.error("--directions takes inbound and/or outbound")
    if a.threads % n or a.window % n or any(q % n for q in a.qps):
        p.error(f"--qps, --threads and --window must be multiples of the {n} peers")
    if min(a.qps) < a.threads or a.window < a.threads:
        p.error("--qps and --window must be at least --threads")
    subprocess.run(["make", "-s", "-j8", "-C", str(HERE)], check=True)
    # Resolve to the experiment network's address, never the control network's.
    a.hub_ip, *a.peer_ips = [socket.gethostbyname(h) for h in [a.hub, *a.peers]]
    for h, ip in zip([a.hub, *a.peers], [a.hub_ip, *a.peer_ips]):
        if not ip.startswith("10.10.1."):
            p.error(f"{h} resolves to {ip}, not to the 10.10.1.x experiment network")
    for h in dict.fromkeys(a.peers):
        if not is_local(h):
            subprocess.run(["scp", "-q", *SSH_OPTS, str(BINARY), f"{h}:{REMOTE}"], check=True)

    # Random order, one full pass per trial: slow drift cannot look like a trend.
    points = []
    for t in range(a.trials):
        one = [(d, q, s, t) for d in a.directions for q in a.qps for s in a.sizes]
        random.Random(t).shuffle(one)
        points += one
    out = a.out or HERE / "results" / time.strftime("%Y%m%d-%H%M%S.jsonl")
    out.parent.mkdir(parents=True, exist_ok=True)
    failed = 0
    began = time.time()
    with open(out, "a") as f:
        for i, (d, q, s, t) in enumerate(points):
            rec = {"direction": d, "qps": q, "size": s, "trial": t, "op": a.op,
                   "pattern": a.pattern, "threads": a.threads, "window": a.window,
                   "peers": a.peers, "hub": a.hub}
            try:
                rec.update(trial(a, d, q, s))
                msg = f"{rec['mops']:8.2f} Mops/s {rec['gbps']:7.2f} Gbps"
                msg += "  LOSS " + str(rec["loss"]) if rec["loss"] else ""
                msg += "  CNP" if rec["congestion"] else ""
            except RuntimeError as e:
                rec["error"], msg = str(e), f"FAILED: {e}"
                failed += 1
            f.write(json.dumps(rec) + "\n")
            f.flush()
            left = (time.time() - began) / (i + 1) * (len(points) - i - 1)
            print(f"[{i + 1}/{len(points)}, {left / 60:.1f} min left] "
                  f"{d:8} qps={q:<6} size={s:<5} {msg}", flush=True)
    print(f"{out}  ({failed} failed)")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
