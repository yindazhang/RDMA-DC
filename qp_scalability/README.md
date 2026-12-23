# QP scalability

Measures RC throughput against the number of QPs while the total number of outstanding operations,
threads and the buffer size stay fixed.

- **Inbound:** all peers write to the hub, which holds N QPs. Shows receiver-side limits.
- **Outbound:** the hub writes to all peers. Shows sender-side limits.

## Layout

| Path | Contents |
|---|---|
| `src/main.cc` | Command line |
| `src/target.cc`, `src/initiator.cc` | The two roles: setup, barrier, reporting |
| `src/worker.*` | Data path: one initiator thread |
| `src/nic.*` | Device, memory region and QP setup |
| `src/control.*` | TCP channel for exchanging QP information |
| `src/counters.*`, `src/histogram.h` | NIC counters, latency histogram |
| `run.py` | Runs the sweeps, writes `results/` |
| `plot/plot.py` | Plots a result file, writes `plot/figures/` |

## Requirements

Run `commands/install.sh` on every node. It installs the packages and lets node0 log in to the
others. Then run everything from the hub (node0). `run.py` builds the binary and copies it to
`/tmp/qp_scale` on the peers.

## Usage

```
# Quick check, under a minute
./run.py --qps 24,3072 --sizes 64 --trials 1 --duration 1

# Full sweep: 24 to 12288 QPs, 3 sizes, 3 trials
./run.py

./plot/plot.py results/<time>.jsonl     # writes plot/figures/<time>.png
```

QP counts, `--threads` and `--window` are totals and must be multiples of the number of peers.
See `./run.py --help` for the rest.

To test the scripts on one node, use `--peers node0,node0,node0`. The numbers are then not
meaningful, because both sides share one NIC and the initiators share cores.

## Reading the results

- `LOSS` (hollow markers in the plot) means packets were lost or retransmitted. Such a point does
  not measure QP scalability.
- `CNP` means congestion control was active and may have throttled senders.
- Latency is the worst value over initiators.
