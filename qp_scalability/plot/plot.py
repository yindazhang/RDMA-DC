#!/usr/bin/env python3
"""Plot throughput against QP count from run.py output, one panel per size.

Lines are medians over trials, bars span min to max. Hollow markers are points
where at least one trial saw loss or retransmission: they do not measure QP
scalability. Also prints the same numbers as a table.
"""
import argparse
import json
from collections import defaultdict
from pathlib import Path
from statistics import median

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

STYLE = {"inbound": ("#257de0", "o", "Inbound (hub receives)"),
         "outbound": ("#f47230", "s", "Outbound (hub sends)")}
INK, MUTED, GRID = "#191919", "#666666", "#e6e6e6"


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("input", type=Path)
    p.add_argument("--out", type=Path, help="default: figures/<input name>.png")
    a = p.parse_args()

    recs = [json.loads(line) for line in open(a.input)]
    good = [r for r in recs if "error" not in r]
    if not good:
        p.error("no successful trials in the input")
    if len({(r["op"], r["pattern"], r["threads"], r["window"], tuple(r["peers"]))
            for r in good}) > 1:
        p.error("the input mixes different configurations; plot them separately")
    points = defaultdict(list)
    for r in good:
        points[r["size"], r["direction"], r["qps"]].append(r)

    print(f"{'size':>6} {'direction':9} {'qps':>6} {'trials':>6} {'Mops/s':>8} {'min':>8} "
          f"{'max':>8} {'Gbps':>7} {'p99 us':>8}  flags")
    for (s, d, q), rs in sorted(points.items()):
        m = [r["mops"] for r in rs]
        lossy, cnp = sum(bool(r["loss"]) for r in rs), sum(bool(r["congestion"]) for r in rs)
        flags = (f"loss {lossy}/{len(rs)} " if lossy else "") + (f"cnp {cnp}/{len(rs)}" if cnp else "")
        print(f"{s:6} {d:9} {q:6} {len(rs):6} {median(m):8.2f} {min(m):8.2f} {max(m):8.2f} "
              f"{median(r['gbps'] for r in rs):7.2f} {median(r['p99_us'] for r in rs):8.1f}  {flags}")
    if len(good) < len(recs):
        print(f"{len(recs) - len(good)} failed trials are not shown")

    sizes = sorted({k[0] for k in points})
    fig, axes = plt.subplots(1, len(sizes), figsize=(4.2 * len(sizes), 3.8), squeeze=False)
    any_loss = False
    for ax, s in zip(axes[0], sizes):
        for d, (color, marker, label) in STYLE.items():
            qs = sorted(q for (s2, d2, q) in points if (s2, d2) == (s, d))
            if not qs:
                continue
            ms = [[r["mops"] for r in points[s, d, q]] for q in qs]
            mid = [median(m) for m in ms]
            err = [[y - min(m) for y, m in zip(mid, ms)], [max(m) - y for y, m in zip(mid, ms)]]
            ax.errorbar(qs, mid, yerr=err, color=color, lw=2, elinewidth=1, label=label, zorder=2)
            for q, y in zip(qs, mid):
                lossy = any(r["loss"] for r in points[s, d, q])
                any_loss |= lossy
                ax.plot(q, y, marker, ms=7, color=color, mfc="white" if lossy else color, zorder=3)
        ax.set_xscale("log", base=2)
        ticks = sorted({k[2] for k in points})
        ax.set_xticks(ticks, [f"{q / 1024:g}K" if q >= 1024 else str(q) for q in ticks],
                      rotation=45)
        ax.minorticks_off()
        ax.set_ylim(0, 1.1 * max(r["mops"] for k, rs in points.items() if k[0] == s for r in rs))
        ax.set_title(f"{s} B", color=INK, fontsize=11)
        ax.set_xlabel("QPs at the hub", color=MUTED)
        ax.grid(axis="y", color=GRID, lw=0.8)
        ax.set_axisbelow(True)
        ax.tick_params(colors=MUTED, length=0)
        for side in ("top", "right", "left"):
            ax.spines[side].set_visible(False)
        ax.spines["bottom"].set_color(GRID)
    axes[0][0].set_ylabel("Throughput (Mops/s)", color=MUTED)
    handles = [plt.Line2D([], [], color=c, marker=m, lw=2, label=l)
               for d, (c, m, l) in STYLE.items() if any(k[1] == d for k in points)]
    if any_loss:
        handles.append(plt.Line2D([], [], color=MUTED, marker="o", mfc="white", lw=0,
                                  label="Loss or retransmission seen"))
    fig.tight_layout(rect=(0, 0, 1, 0.91))  # leaves a strip on top for the legend
    fig.legend(handles=handles, loc="upper center", ncol=3, frameon=False, labelcolor=INK)
    out = a.out or Path(__file__).resolve().parent / "figures" / f"{a.input.stem}.png"
    out.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(out, dpi=160)
    print(out)


if __name__ == "__main__":
    main()
