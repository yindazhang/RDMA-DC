// Verbs objects: device, memory region, QPs.
#pragma once

#include <infiniband/verbs.h>

#include <cstddef>
#include <cstdint>
#include <string>

#include "common.h"
#include "control.h"

struct Nic {
  ibv_context* ctx;
  ibv_pd* pd;
  ibv_mr* mr;
  char* buf;
  size_t len;
  ibv_mtu mtu;
  int gid_index;
  ibv_gid gid;
  std::string name;
};

Nic OpenNic(const Options& o);
ibv_pd* MakeThreadPd(const Nic& n);
ibv_qp* CreateQp(ibv_pd* pd, ibv_cq* cq, int depth);  // leaves the QP in INIT
void ConnectQp(const Nic& n, ibv_qp* qp, uint32_t psn, const QpInfo& peer, ibv_mtu mtu);
