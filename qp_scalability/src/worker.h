// One initiator thread: a closed loop of RDMA operations over its own QPs.
#pragma once

#include <infiniband/verbs.h>

#include <atomic>
#include <cstdint>
#include <vector>

#include "common.h"
#include "histogram.h"
#include "nic.h"

struct RemoteQp {
  ibv_qp* qp;
  uint64_t raddr, rlen;
  uint32_t rkey;
  int target;
  int inflight = 0;
};

struct alignas(64) Worker {
  std::vector<RemoteQp> qps;
  ibv_cq* cq = nullptr;
  ibv_pd* pd = nullptr;  // parent domain, see MakeThreadPd
  int window = 0, depth = 0;
  uint64_t ops = 0;
  Histogram lat;
};

enum Phase { kWarmup, kMeasure, kStop };

void RunWorker(Worker& w, const Nic& n, const Options& o, int id, std::atomic<int>& phase);
