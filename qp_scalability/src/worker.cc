#include "worker.h"

#include <sched.h>

#include <chrono>
#include <thread>

static uint64_t NowNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void RunWorker(Worker& w, const Nic& n, const Options& o, int id, std::atomic<int>& phase) {
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(id % std::thread::hardware_concurrency(), &set);
  sched_setaffinity(0, sizeof set, &set);

  const size_t nq = w.qps.size(), slots = n.len / o.size;
  const bool random = o.pattern == "rand";
  uint64_t rng = 0x9e3779b97f4a7c15ull * (id + 1);
  size_t next = 0, slot = slots / o.threads * id;
  int inflight = 0;
  // wr_id packs the QP index (low 20 bits) and the post time (ns, 44 bits).
  constexpr uint64_t kTimeMask = (1ull << 44) - 1;

  auto post = [&] {
    if (random) {
      rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
      next = rng % nq;
    }
    while (w.qps[next].inflight == w.depth) next = next + 1 == nq ? 0 : next + 1;
    RemoteQp& q = w.qps[next];
    uint64_t off = slot * o.size;
    slot = slot + 1 == slots ? 0 : slot + 1;
    ibv_sge sge{reinterpret_cast<uint64_t>(n.buf) + off, uint32_t(o.size), n.mr->lkey};
    ibv_send_wr wr{}, *bad;
    wr.wr_id = (NowNs() & kTimeMask) << 20 | next;
    wr.sg_list = &sge;
    wr.num_sge = 1;
    wr.opcode = o.op == "read" ? IBV_WR_RDMA_READ : IBV_WR_RDMA_WRITE;
    wr.send_flags = IBV_SEND_SIGNALED;
    wr.wr.rdma.remote_addr = q.raddr + off;
    wr.wr.rdma.rkey = q.rkey;
    CHECK(!ibv_post_send(q.qp, &wr, &bad), "ibv_post_send");
    q.inflight++, inflight++;
    next = next + 1 == nq ? 0 : next + 1;
  };

  while (inflight < w.window) post();
  ibv_wc wc[16];
  while (true) {
    int p = phase.load(std::memory_order_relaxed);
    if (p == kStop && !inflight) break;
    int c = ibv_poll_cq(w.cq, 16, wc);
    CHECK(c >= 0, "ibv_poll_cq");
    if (!c) continue;
    uint64_t now = NowNs() & kTimeMask;
    for (int i = 0; i < c; i++) {
      CHECK(wc[i].status == IBV_WC_SUCCESS, "completion error: %s",
            ibv_wc_status_str(wc[i].status));
      w.qps[wc[i].wr_id & 0xfffff].inflight--;
      inflight--;
      if (p == kMeasure) {
        w.ops++;
        w.lat.Add((now - (wc[i].wr_id >> 20)) & kTimeMask);
      }
      if (p != kStop) post();
    }
  }
}
