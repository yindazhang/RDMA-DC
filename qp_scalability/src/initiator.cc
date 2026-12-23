// Active side: connects its QPs, runs the workers and reports the result.
#include "roles.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "control.h"
#include "counters.h"
#include "nic.h"
#include "worker.h"

using Clock = std::chrono::steady_clock;

int RunInitiator(Options o) {
  Nic n = OpenNic(o);
  const int nt = int(o.targets.size());
  CHECK(o.qps % nt == 0, "--qps %d is not a multiple of the %d targets", o.qps, nt);
  const int per_target = o.qps / nt;
  // Not capped silently: a sweep must keep the thread count fixed.
  CHECK(o.threads <= o.qps && o.threads <= o.window,
        "--threads %d needs at least as many --qps and --window", o.threads);
  std::vector<Worker> workers(o.threads);
  for (int t = 0; t < o.threads; t++) {
    Worker& w = workers[t];
    w.window = o.window / o.threads + (t < o.window % o.threads);
    int nq = o.qps / o.threads + (t < o.qps % o.threads);
    // Enough room for the window, plus slack so that one slow QP does not
    // immediately perturb the access pattern.
    w.depth = std::min(w.window, 2 * ((w.window + nq - 1) / nq) + 2);
    w.cq = ibv_create_cq(n.ctx, w.window + 16, nullptr, nullptr, 0);
    CHECK(w.cq, "ibv_create_cq");
    w.pd = MakeThreadPd(n);
  }

  // QPs are numbered round-robin over targets, then dealt round-robin to
  // workers, so QP counts per worker differ by at most one.
  auto owner = [&](int t, int i) -> Worker& { return workers[(i * nt + t) % o.threads]; };
  std::vector<int> fds;
  for (int t = 0; t < nt; t++) {
    std::string host = o.targets[t];
    int port = o.port;
    if (size_t c = host.find(':'); c != std::string::npos)
      port = std::stoi(host.substr(c + 1)), host.resize(c);
    int fd = Connect(host, port);
    Hello h{kMagic, uint32_t(per_target)};
    std::vector<QpInfo> mine(per_target), theirs(per_target);
    std::vector<ibv_qp*> qps(per_target);
    for (int i = 0; i < per_target; i++) {
      Worker& w = owner(t, i);
      qps[i] = CreateQp(w.pd, w.cq, w.depth);
      mine[i] = {qps[i]->qp_num, uint32_t(lrand48() & 0xffffff), n.gid};
    }
    SendAll(fd, &h, sizeof h);
    SendAll(fd, mine.data(), per_target * sizeof(QpInfo));
    Region r;
    RecvAll(fd, &r, sizeof r);
    CHECK(r.len >= n.len, "target buffer is smaller than ours; use the same --buf");
    RecvAll(fd, theirs.data(), per_target * sizeof(QpInfo));
    ibv_mtu mtu = std::min(n.mtu, ibv_mtu(r.mtu));
    CHECK(mtu == ibv_mtu(r.mtu), "path MTU differs between nodes");
    for (int i = 0; i < per_target; i++) {
      ConnectQp(n, qps[i], mine[i].psn, theirs[i], mtu);
      owner(t, i).qps.push_back({qps[i], r.addr, r.len, r.rkey, t});
    }
    fds.push_back(fd);
  }
  // Interleave targets so consecutive posts go to different targets.
  for (auto& w : workers) {
    std::vector<std::vector<RemoteQp>> by(nt);
    for (auto& q : w.qps) by[q.target].push_back(q);
    w.qps.clear();
    for (size_t r = 0, more = 1; more; r++) {
      more = 0;
      for (auto& v : by)
        if (r < v.size()) w.qps.push_back(v[r]), more = 1;
    }
  }

  char b;
  for (int fd : fds) SendAll(fd, "r", 1);
  for (int fd : fds) RecvAll(fd, &b, 1);

  std::atomic<int> phase{kWarmup};
  std::vector<std::thread> th;
  for (int t = 0; t < o.threads; t++)
    th.emplace_back(RunWorker, std::ref(workers[t]), std::cref(n), std::cref(o), t,
                    std::ref(phase));
  auto secs = [](double s) { return std::chrono::duration<double>(s); };
  std::this_thread::sleep_for(secs(o.warmup));
  auto before = ReadCounters(o.dev);
  auto t0 = Clock::now();
  phase = kMeasure;
  std::this_thread::sleep_for(secs(o.duration));
  phase = kStop;
  double el = std::chrono::duration<double>(Clock::now() - t0).count();
  auto after = ReadCounters(o.dev);
  for (auto& t : th) t.join();

  uint64_t ops = 0;
  Histogram lat;
  for (auto& w : workers) ops += w.ops, lat.Merge(w.lat);
  printf(
      "{\"role\": \"initiator\", \"dev\": \"%s\", \"op\": \"%s\", \"pattern\": \"%s\", "
      "\"qps\": %d, \"targets\": %d, \"size\": %d, \"window\": %d, \"threads\": %d, "
      "\"seconds\": %.3f, \"mops\": %.4f, \"gbps\": %.4f, \"p50_us\": %.2f, \"p99_us\": %.2f, "
      "\"p999_us\": %.2f, \"counters\": %s}\n",
      o.dev.c_str(), o.op.c_str(), o.pattern.c_str(), o.qps, nt, o.size, o.window, o.threads, el,
      ops / el / 1e6, ops * 8.0 * o.size / el / 1e9, lat.Quantile(.5) / 1e3,
      lat.Quantile(.99) / 1e3, lat.Quantile(.999) / 1e3, CounterDelta(before, after).c_str());
  fflush(stdout);

  for (int fd : fds) SendAll(fd, "d", 1);
  for (int fd : fds) RecvAll(fd, &b, 1);
  for (auto& w : workers)
    for (auto& q : w.qps) ibv_destroy_qp(q.qp);
  return 0;
}
