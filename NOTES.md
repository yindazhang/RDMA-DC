# RDMA-DC: progress notes

Last updated: 2026-12-23

**Status:** Test 1 is ready to run but blocked on SSH from node0 to node1-3. The experiment now has
100G ConnectX-5 links and the benchmark works over loopback on node0. **There are no multi-node
results yet**. Next step: [Restart here](#restart-here).

## 1. Research idea

Bound the number of receiver-side QPs per NIC (e.g. 32). A sender first obtains a receiver QP's
information (QPN, PSN, key), then uses that QP for exactly one request. The goal is to address
incast and QP scalability together. Design details are deferred.

### Assessment so far

As stated, probably not novel enough for SIGCOMM/NSDI. A narrower version looks more promising:

> **The QP is the grant.** One receiver-issued token carries the transport context, a byte budget
> and permission to send. A sender without a token has no state at the receiver.

Possible contributions:

- One mechanism that beats DCT plus a separate receiver-driven congestion control.
- Safe QP reuse: late packets from the previous sender, a lost final ACK, a sender that dies while
  holding a slot.
- Microsecond-scale QP rebinding on commodity NICs.

### Closest related work

| Work | Overlap | Difference |
|---|---|---|
| [Mellanox DC patent](https://patents.google.com/patent/US8761189B2/en) / DCT | Pool of responder contexts reused across senders; NAK and backoff when it is empty | Sender-initiated; the pool is not used to schedule traffic |
| [Ultra Ethernet](https://arxiv.org/pdf/2508.08906) | On-demand connections; target can supply the starting PSN; optional receiver credits (RCCC) | Connection state and credits are separate mechanisms |
| [FLOCK](https://multics69.github.io/pages/pubs/flock-monga-sosp21.pdf) (SOSP'21) | Receiver caps active QPs (256) by declining credits | QPs stay bound to one sender; RPC only |
| [ScaleRPC](https://chenyoumin1993.github.io/papers/eurosys19-scalerpc.pdf) (EuroSys'19) | Time-slices groups of clients | Per-client QPs still exist |
| [STORM](https://www.microsoft.com/en-us/research/wp-content/uploads/2026/07/3789240.3829117.pdf) (2026) | Receiver admits at most two active QPs for messages above one BDP | Does not reduce QP state |
| [SRC](https://www.microsoft.com/en-us/research/wp-content/uploads/2025/06/APNet25_Decouple_QP_and_Connection.pdf) (APNet'25) | Decouples QPs from connections | No incast control |
| [HPE patent](https://patents.google.com/patent/US12438938B2/en) | Receiver schedules fetches by number of pending senders | Does not address QP state |

Also compare against SIRD (NSDI'25) and Homa. The two patents were only read as page summaries;
read them in full before relying on the table.

### Main risks

1. **The receiver may not be the QP bottleneck.** ScaleRPC (ConnectX-3) saw inbound WRITE
   throughput unaffected by client count, while outbound fell from 20 to 2 Mops/s between 10 and
   800 clients. FLOCK (ConnectX-5) saw a server drop beyond about 704 QPs, but for inbound READs.
2. **Bounding QPs does not bound incast.** At 400 Gbps and 10 us RTT, one BDP is about 500 KB, so
   32 QPs sending one BDP each is still 16 MB. A byte limit is needed as well.
3. **One QP per request hurts small messages.** With 32 slots, each held for one RTT plus
   transmission time, the ceiling is about 26 Gbps at 1 KB, 104 Gbps at 4 KB and 400 Gbps at 16 KB
   (calculated for the same link, not measured).

## 2. Evaluation plan

1. **Inbound WRITE vs. QP count** (about 32 to 16K QPs, several message sizes). If throughput stays
   flat, drop the QP-scalability claim or move it to the sender side. *In progress.*
2. **DCT under incast**, fan-in 8 to 512. Look for NAK/backoff collapse and poor tail latency. This
   is the most important test for the motivation. Fan-in above 3 needs several initiators per node.
3. **Baseline: receiver-issued READs from a pool of 32 DC initiator QPs.** If this performs well,
   most of the idea's benefit is already available.

Tests 2 and 3 need the ConnectX-5; Broadcom NICs do not support DCT.

### Design of test 1

With 4 nodes, each run has one hub and three peers:

- **Inbound:** three senders to one receiver. The receiver holds N QPs, each sender N/3.
- **Outbound:** one sender to three receivers. The sender holds N QPs, each receiver N/3.

Comparing the two at the same N separates receiver-side limits from sender-side limits. Without the
outbound case, a sender bottleneck could be mistaken for a receiver one.

Total outstanding operations, buffer size and total thread count stay fixed as N changes. Every
request has its own doorbell and completion, so batching cannot look like a QP effect. This is why
`perftest` is not used: its queue depth is per QP, so its load grows with N.

## 3. Environment findings (4x d6515, Ubuntu 24.04, kernel 6.8)

- **ConnectX-5 Ex, 100G:** `mlx5_0` / `enp65s0f0np0` is active on node0 with 10.10.1.x, MTU 9000
  (RoCE MTU 4096), firmware 16.28.4512, global pause on in both directions. All peers answer ping;
  their RDMA state has not been checked.
- **Broadcom BCM57414, 25G:** control network only. RDMA was broken on it in the previous
  experiment (memory registration timed out in firmware, `rc = -110`). Do not use it.
- **SSH:** node0's key is not accepted by node1-3. `run.py` needs this.
- A new experiment must request 100G links explicitly (`lan.bandwidth = 100000000` in geni-lib, or
  Parameterize > Advanced > Link Speed). Otherwise only the 25G port is connected.

## 4. Code status: `qp_scalability/`

- `src/`: `qp_scale`, an RC WRITE/READ benchmark with `target` and `initiator` roles.
- `run.py`: inbound and outbound sweeps, repeated trials in random order, JSON lines output. Flags
  points with loss, retransmission or congestion notifications.
- `plot/plot.py`: figure and table from a result file.
- `README.md`: file layout and usage.

Checked over loopback on node0 only (initiator and target share one NIC, so absolute numbers mean
little):

- One thread, 8 QPs: 2.56 Mops/s at 64 B and 113 Gbps at 4 KB. `ib_write_bw` with the same total
  window and no batching: 2.64 Mops/s and 117 Gbps.
- **Doorbell sharing was a confounder.** By default mlx5 shares a few doorbell registers among QPs,
  so threads contend once QPs outnumber registers. With 8 threads, 8 to 32 QPs lost about 21%
  before the fix and about 7% after giving each thread its own thread domain.
- One thread tops out near 2.5 Mops/s, so too few threads would hide a NIC limit. The sweep uses
  24 threads in total.

To do:

- [ ] Repeat the `ib_write_bw` comparison between two nodes.
- [ ] Confirm that 24 threads are enough: the low-QP points should not rise with more threads.
- [ ] Run the full sweep and decide whether to keep the receiver-side claim.

## Restart here

1. **Run `commands/install.sh` on all four nodes.** It installs the RDMA packages and authorizes
   node0's key. A new experiment gives node0 a new key: run the script there first, put the
   printed key into `NODE0_PUBKEY`, push, then run it on the other nodes.
2. **Check the NIC on every node:** `ibv_devinfo | grep -E "hca_id|state"` must show `mlx5_0` active.
3. **On node0**, run the quick check and the full sweep from `qp_scalability/README.md`.
4. Continue with the to-do list in section 4.
