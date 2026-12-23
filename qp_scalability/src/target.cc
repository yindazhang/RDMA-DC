// Passive side: owns the buffer, accepts initiators, runs no data-path code.
#include "roles.h"

#include <vector>

#include "control.h"
#include "counters.h"
#include "nic.h"

int RunTarget(const Options& o) {
  Nic n = OpenNic(o);
  ibv_cq* cq = ibv_create_cq(n.ctx, 16, nullptr, nullptr, 0);
  CHECK(cq, "ibv_create_cq");
  int lfd = Listen(o.port);
  std::vector<int> fds;
  std::vector<ibv_qp*> qps;
  for (int c = 0; c < o.clients; c++) {
    int fd = Accept(lfd);
    Hello h;
    RecvAll(fd, &h, sizeof h);
    CHECK(h.magic == kMagic, "unexpected client");
    std::vector<QpInfo> theirs(h.nqp), mine(h.nqp);
    RecvAll(fd, theirs.data(), h.nqp * sizeof(QpInfo));
    Region r{reinterpret_cast<uint64_t>(n.buf), n.len, n.mr->rkey, uint32_t(n.mtu)};
    for (uint32_t i = 0; i < h.nqp; i++) {
      ibv_qp* qp = CreateQp(n.pd, cq, 1);
      mine[i] = {qp->qp_num, uint32_t(lrand48() & 0xffffff), n.gid};
      ConnectQp(n, qp, mine[i].psn, theirs[i], n.mtu);
      qps.push_back(qp);
    }
    SendAll(fd, &r, sizeof r);
    SendAll(fd, mine.data(), h.nqp * sizeof(QpInfo));
    fds.push_back(fd);
  }
  // Barrier: every initiator reports ready, then all are released together.
  char b;
  for (int fd : fds) RecvAll(fd, &b, 1);
  auto before = ReadCounters(o.dev);
  for (int fd : fds) SendAll(fd, "g", 1);
  for (int fd : fds) RecvAll(fd, &b, 1);
  auto after = ReadCounters(o.dev);
  printf("{\"role\": \"target\", \"dev\": \"%s\", \"qps\": %zu, \"counters\": %s}\n",
         o.dev.c_str(), qps.size(), CounterDelta(before, after).c_str());
  fflush(stdout);
  for (int fd : fds) SendAll(fd, "d", 1);
  // Destroying QPs explicitly keeps the next run from racing with cleanup.
  for (auto* qp : qps) ibv_destroy_qp(qp);
  return 0;
}
