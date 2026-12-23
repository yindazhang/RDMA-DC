# RDMA-DC: progress notes

Last updated: 2026-12-23

**Status:** Test 1 is blocked. The CloudLab experiment only has 25G Broadcom links, and RDMA on
that NIC is broken. The benchmark compiles but has never completed a run, so **there are no results
yet**. Next step: start a 100G experiment and continue from [Restart here](#restart-here).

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

| NIC | Interfaces | State |
|---|---|---|
| Broadcom BCM57414, 25G | `enp1s0f0np0` (control), `enp1s0f1np1` (10.10.1.x) | IP works, RDMA does not |
| ConnectX-5 Ex, 100G | `enp65s0f0np0`, `enp65s0f1np1` | No link |

- **Broadcom:** memory registration times out in firmware (`Failed to allocate MR rc = -110` in
  `dmesg`), also with `ib_write_bw`. RoCE errors with the same code were already logged at boot. A
  reboot was not tried.
- **ConnectX-5:** the card, firmware (16.28.4512), PCIe (Gen4 x16) and cables look healthy, but
  `ethtool` reports `Autoneg, No partner detected`. The CloudLab manifest only allocates the 25G
  port, so the switch side is most likely disabled. This cannot be fixed from the node.
- **SSH:** node0's key is not accepted by node1-3. Multi-node scripts need this.

## 4. Code status: `qp_scalability/`

- `qp_scale.cc`: RC WRITE/READ benchmark with `target` and `initiator` roles. Reports Mops/s, Gbps,
  latency percentiles and NIC counter changes as JSON.
- `Makefile`: `make` builds `build/qp_scale` (ignored by git).

It compiles without warnings, but it stopped at memory registration on the Broadcom NIC. Everything
after that point (connection setup, data path, statistics) is **untested**.

To do:

- [ ] Fix thread assignment: threads are capped at the QPs *per target*, so the outbound case uses
      fewer threads than intended when QPs are few. Spread QPs over threads globally instead.
- [ ] Validate on ConnectX-5 against `ib_write_bw` at a small QP count.
- [ ] Write the run script (inbound and outbound sweeps, repeated trials, JSON output).
- [ ] Flag points with retransmissions or drops; they measure loss, not QP scalability.
- [ ] Write the plotting script and a short README.

## Restart here

1. **Start a new CloudLab experiment** with 4 d6515 nodes and 100G links.
   - Standard `small-lan` profile: Parameterize > Advanced > Link Speed > 100Gb/s.
   - Own geni-lib profile: `lan.bandwidth = 100000000` (kbps).
   - Mount the temporary filesystem at `/mydata`.
2. **Set up node0:** clone this repo into `/mydata`, run `commands/install.sh`, then install the
   RDMA packages, which that script does not include:

   ```
   sudo apt-get install -y g++ make libibverbs-dev ibverbs-utils perftest
   ```

3. **Check the NIC** on every node. One mlx5 port must be active and hold the 10.10.1.x address:

   ```
   ip -br addr
   ibv_devinfo | grep -E "hca_id|state"
   ```

4. **Allow SSH from node0 to node1-3**, by agent forwarding (`ssh -A`) or by adding node0's public
   key to `~/.ssh/authorized_keys` on each node.
5. **Smoke test.** Use the active device from step 3 (`mlx5_0` or `mlx5_1`):

   ```
   cd /mydata/RDMA-DC/qp_scalability && make
   # node0
   ./build/qp_scale --role target --dev mlx5_0 --clients 1
   # node1 (copy the binary there first)
   ./qp_scale --role initiator --dev mlx5_0 --targets 10.10.1.1 --qps 32 --size 64
   ```

6. Continue with the to-do list in section 4.
