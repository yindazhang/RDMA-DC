// qp_scale: RC throughput as a function of the number of QPs, with the offered
// load (total outstanding operations) held constant.
//
//   target     passive side: owns the buffer, accepts N initiators, runs no
//              data-path code.
//   initiator  active side: spreads its QPs evenly over one or more targets
//              and posts RDMA WRITE (or READ) in a closed loop.
//
// Every work request gets its own doorbell and its own completion, at every QP
// count. Batching would otherwise be possible only when QPs are few and would
// look like a QP-scalability effect.

#include <arpa/inet.h>
#include <dirent.h>
#include <infiniband/verbs.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;

#define DIE(...)                                                     \
  do {                                                               \
    fprintf(stderr, "qp_scale:%d: ", __LINE__);                      \
    fprintf(stderr, __VA_ARGS__);                                    \
    fprintf(stderr, " (errno: %s)\n", strerror(errno));              \
    exit(1);                                                         \
  } while (0)
#define CHECK(cond, ...) \
  do {                   \
    if (!(cond)) DIE(__VA_ARGS__); \
  } while (0)

struct Options {
  std::string role, dev, op = "write", pattern = "rr";
  std::vector<std::string> targets;
  int gid = -1, port = 18515, clients = 1;
  int qps = 32, size = 64, window = 128, threads = 8;
  double warmup = 1, duration = 5;
  size_t buf = 4u << 20;
};

// ---------------------------------------------------------------- TCP control

struct Hello {  // initiator -> target
  uint32_t magic, nqp;
};
struct Region {  // target -> initiator
  uint64_t addr;
  uint64_t len;
  uint32_t rkey;
  uint32_t mtu;
};
struct QpInfo {
  uint32_t qpn, psn;
  ibv_gid gid;
};
constexpr uint32_t kMagic = 0x51505343;

void SendAll(int fd, const void* p, size_t n) {
  auto c = static_cast<const char*>(p);
  while (n) {
    ssize_t r = send(fd, c, n, MSG_NOSIGNAL);
    CHECK(r > 0, "control connection lost (send)");
    c += r, n -= r;
  }
}
void RecvAll(int fd, void* p, size_t n) {
  auto c = static_cast<char*>(p);
  while (n) {
    ssize_t r = recv(fd, c, n, 0);
    CHECK(r > 0, "control connection lost (recv)");
    c += r, n -= r;
  }
}

int Listen(int port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = INADDR_ANY;
  CHECK(!bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a), "bind port %d", port);
  CHECK(!listen(fd, 64), "listen");
  return fd;
}

int Connect(const std::string& host, int port) {
  addrinfo hints{}, *res;
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  CHECK(!getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res),
        "cannot resolve %s", host.c_str());
  for (int i = 0; i < 100; i++) {  // the target may still be starting
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    if (!connect(fd, res->ai_addr, res->ai_addrlen)) {
      setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
      freeaddrinfo(res);
      return fd;
    }
    close(fd);
    usleep(100000);
  }
  DIE("cannot connect to %s:%d", host.c_str(), port);
}

// ---------------------------------------------------------------- RDMA setup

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

// Prefer a RoCE v2 GID that maps an IPv4 address, else any RoCE v2 GID
// (link-local works because all nodes share one L2 segment).
int PickGid(ibv_context* ctx, const std::string& dev, int entries) {
  int fallback = -1;
  for (int i = 0; i < entries; i++) {
    std::ifstream f("/sys/class/infiniband/" + dev + "/ports/1/gid_attrs/types/" +
                    std::to_string(i));
    std::string type;
    if (!std::getline(f, type) || type != "RoCE v2") continue;
    ibv_gid g;
    if (ibv_query_gid(ctx, 1, i, &g)) continue;
    static const uint8_t v4[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    if (!memcmp(g.raw, v4, 12)) return i;
    if (fallback < 0) fallback = i;
  }
  return fallback;
}

Nic OpenNic(const Options& o) {
  Nic n{};
  n.name = o.dev;
  int num;
  ibv_device** list = ibv_get_device_list(&num);
  CHECK(list, "ibv_get_device_list");
  for (int i = 0; i < num; i++)
    if (o.dev == ibv_get_device_name(list[i])) n.ctx = ibv_open_device(list[i]);
  CHECK(n.ctx, "cannot open device '%s'", o.dev.c_str());
  ibv_free_device_list(list);
  ibv_port_attr pa;
  CHECK(!ibv_query_port(n.ctx, 1, &pa), "ibv_query_port");
  CHECK(pa.state == IBV_PORT_ACTIVE, "%s port 1 is not active", o.dev.c_str());
  n.mtu = pa.active_mtu;
  n.gid_index = o.gid >= 0 ? o.gid : PickGid(n.ctx, o.dev, pa.gid_tbl_len);
  CHECK(n.gid_index >= 0, "no RoCE v2 GID on %s", o.dev.c_str());
  CHECK(!ibv_query_gid(n.ctx, 1, n.gid_index, &n.gid), "ibv_query_gid");
  n.pd = ibv_alloc_pd(n.ctx);
  CHECK(n.pd, "ibv_alloc_pd");
  // The buffer size does not depend on the QP count, so address-translation
  // and CPU-cache footprints are the same at every point of a sweep.
  n.len = o.buf;
  n.buf = static_cast<char*>(mmap(nullptr, n.len, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0));
  CHECK(n.buf != MAP_FAILED, "mmap");
  n.mr = ibv_reg_mr(n.pd, n.buf, n.len,
                    IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ);
  CHECK(n.mr, "ibv_reg_mr");
  return n;
}

ibv_qp* CreateQp(const Nic& n, ibv_cq* cq, int depth) {
  ibv_qp_init_attr ia{};
  ia.send_cq = ia.recv_cq = cq;
  ia.qp_type = IBV_QPT_RC;
  ia.cap.max_send_wr = depth;
  ia.cap.max_recv_wr = 1;
  ia.cap.max_send_sge = ia.cap.max_recv_sge = 1;
  ibv_qp* qp = ibv_create_qp(n.pd, &ia);
  CHECK(qp, "ibv_create_qp");
  ibv_qp_attr a{};
  a.qp_state = IBV_QPS_INIT;
  a.port_num = 1;
  a.qp_access_flags = IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ;
  CHECK(!ibv_modify_qp(qp, &a,
                       IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS),
        "modify INIT");
  return qp;
}

constexpr int kMaxRdAtomic = 16;

void ConnectQp(const Nic& n, ibv_qp* qp, uint32_t psn, const QpInfo& peer, ibv_mtu mtu) {
  ibv_qp_attr a{};
  a.qp_state = IBV_QPS_RTR;
  a.path_mtu = mtu;
  a.dest_qp_num = peer.qpn;
  a.rq_psn = peer.psn;
  a.max_dest_rd_atomic = kMaxRdAtomic;
  a.min_rnr_timer = 12;
  a.ah_attr.is_global = 1;
  a.ah_attr.port_num = 1;
  a.ah_attr.grh.dgid = peer.gid;
  a.ah_attr.grh.sgid_index = n.gid_index;
  a.ah_attr.grh.hop_limit = 64;
  CHECK(!ibv_modify_qp(qp, &a,
                       IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN |
                           IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER),
        "modify RTR");
  memset(&a, 0, sizeof a);
  a.qp_state = IBV_QPS_RTS;
  a.sq_psn = psn;
  a.timeout = 14;
  a.retry_cnt = 7;
  a.rnr_retry = 7;
  a.max_rd_atomic = kMaxRdAtomic;
  CHECK(!ibv_modify_qp(qp, &a,
                       IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY |
                           IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC),
        "modify RTS");
}

// ---------------------------------------------------------------- NIC counters

std::map<std::string, uint64_t> ReadCounters(const std::string& dev) {
  std::map<std::string, uint64_t> m;
  std::string dir = "/sys/class/infiniband/" + dev + "/ports/1/hw_counters";
  if (DIR* d = opendir(dir.c_str())) {
    while (dirent* e = readdir(d)) {
      if (e->d_name[0] == '.' || !strcmp(e->d_name, "lifespan")) continue;
      std::ifstream f(dir + "/" + e->d_name);
      uint64_t v;
      if (f >> v) m[e->d_name] = v;
    }
    closedir(d);
  }
  return m;
}

// Counters that changed, as a JSON object.
std::string CounterDelta(const std::map<std::string, uint64_t>& a,
                         const std::map<std::string, uint64_t>& b) {
  std::ostringstream s;
  s << "{";
  bool first = true;
  for (auto& [k, v] : b) {
    auto it = a.find(k);
    if (it == a.end() || it->second == v || !k.rfind("active_", 0) || !k.rfind("watermark_", 0))
      continue;
    s << (first ? "" : ", ") << "\"" << k << "\": " << int64_t(v - it->second);
    first = false;
  }
  s << "}";
  return s.str();
}

// ---------------------------------------------------------------- target

int RunTarget(const Options& o) {
  Nic n = OpenNic(o);
  ibv_cq* cq = ibv_create_cq(n.ctx, 16, nullptr, nullptr, 0);
  CHECK(cq, "ibv_create_cq");
  int lfd = Listen(o.port);
  std::vector<int> fds;
  std::vector<ibv_qp*> qps;
  for (int c = 0; c < o.clients; c++) {
    int fd = accept(lfd, nullptr, nullptr), one = 1;
    CHECK(fd >= 0, "accept");
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    Hello h;
    RecvAll(fd, &h, sizeof h);
    CHECK(h.magic == kMagic, "unexpected client");
    std::vector<QpInfo> theirs(h.nqp), mine(h.nqp);
    RecvAll(fd, theirs.data(), h.nqp * sizeof(QpInfo));
    Region r{reinterpret_cast<uint64_t>(n.buf), n.len, n.mr->rkey, uint32_t(n.mtu)};
    for (uint32_t i = 0; i < h.nqp; i++) {
      ibv_qp* qp = CreateQp(n, cq, 1);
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

// ---------------------------------------------------------------- initiator

struct RemoteQp {
  ibv_qp* qp;
  uint64_t raddr, rlen;
  uint32_t rkey;
  int inflight = 0;
};

// Log-linear latency histogram: 32 sub-buckets per power of two (~3% error).
struct Histogram {
  std::vector<uint64_t> b = std::vector<uint64_t>(64 * 32);
  static int Index(uint64_t ns) {
    if (ns < 32) return int(ns);
    int e = 63 - __builtin_clzll(ns);
    return (e - 4) * 32 + int((ns >> (e - 5)) & 31);
  }
  static double Value(int i) {
    if (i < 32) return i;
    return std::ldexp(32 + i % 32 + 0.5, i / 32 - 1);
  }
  void Add(uint64_t ns) { b[Index(ns)]++; }
  void Merge(const Histogram& h) {
    for (size_t i = 0; i < b.size(); i++) b[i] += h.b[i];
  }
  double Quantile(double q) const {
    uint64_t total = 0, acc = 0;
    for (auto v : b) total += v;
    for (size_t i = 0; i < b.size(); i++)
      if ((acc += b[i]) && acc >= q * total) return Value(int(i));
    return 0;
  }
};

uint64_t NowNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
      .count();
}

struct alignas(64) Worker {
  std::vector<RemoteQp> qps;
  ibv_cq* cq = nullptr;
  int window = 0, depth = 0;
  uint64_t ops = 0;
  Histogram lat;
};

enum Phase { kWarmup, kMeasure, kStop };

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

int RunInitiator(Options o) {
  Nic n = OpenNic(o);
  const int nt = int(o.targets.size());
  CHECK(o.qps % nt == 0, "--qps %d is not a multiple of the %d targets", o.qps, nt);
  const int per_target = o.qps / nt;
  o.threads = std::min({o.threads, per_target, o.window});
  std::vector<Worker> workers(o.threads);
  for (int t = 0; t < o.threads; t++) {
    Worker& w = workers[t];
    w.window = o.window / o.threads + (t < o.window % o.threads);
    int nq = nt * (per_target / o.threads + (t < per_target % o.threads));
    // Enough room for the window, plus slack so that one slow QP does not
    // immediately perturb the access pattern.
    w.depth = std::min(w.window, 2 * ((w.window + nq - 1) / nq) + 2);
    w.cq = ibv_create_cq(n.ctx, w.window + 16, nullptr, nullptr, 0);
    CHECK(w.cq, "ibv_create_cq");
  }

  // QP i of every target goes to worker i % threads, so each worker holds the
  // same number of QPs to each target.
  std::vector<int> fds;
  for (int t = 0; t < nt; t++) {
    int fd = Connect(o.targets[t], o.port);
    Hello h{kMagic, uint32_t(per_target)};
    std::vector<QpInfo> mine(per_target), theirs(per_target);
    std::vector<ibv_qp*> qps(per_target);
    for (int i = 0; i < per_target; i++) {
      Worker& w = workers[i % o.threads];
      qps[i] = CreateQp(n, w.cq, w.depth);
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
      workers[i % o.threads].qps.push_back({qps[i], r.addr, r.len, r.rkey});
    }
    fds.push_back(fd);
  }
  // Interleave targets so consecutive posts go to different targets.
  for (auto& w : workers) {
    const size_t rows = w.qps.size() / nt;
    std::vector<RemoteQp> mixed;
    for (size_t r = 0; r < rows; r++)
      for (int t = 0; t < nt; t++) mixed.push_back(w.qps[t * rows + r]);
    w.qps.swap(mixed);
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

// ---------------------------------------------------------------- main

const char kUsage[] =
    "usage: qp_scale --role target    --dev DEV [--clients N] [common]\n"
    "       qp_scale --role initiator --dev DEV --targets H1,H2,.. [--qps N] [--size B]\n"
    "                [--window OPS] [--threads N] [--op write|read] [--pattern rr|rand]\n"
    "                [--warmup S] [--duration S] [common]\n"
    "common: [--port P] [--gid INDEX] [--buf BYTES]\n"
    "--qps and --window are totals for this initiator, over all targets and threads.\n";

int main(int argc, char** argv) {
  Options o;
  srand48(time(nullptr) ^ getpid());  // fresh PSNs on every run
  for (int i = 1; i < argc; i += 2) {
    std::string k = argv[i];
    if (i + 1 >= argc) {
      fputs(kUsage, stderr);
      return 2;
    }
    std::string v = argv[i + 1];
    if (k == "--role") o.role = v;
    else if (k == "--dev") o.dev = v;
    else if (k == "--targets") {
      std::stringstream s(v);
      for (std::string h; std::getline(s, h, ',');) o.targets.push_back(h);
    }
    else if (k == "--clients") o.clients = std::stoi(v);
    else if (k == "--qps") o.qps = std::stoi(v);
    else if (k == "--size") o.size = std::stoi(v);
    else if (k == "--window") o.window = std::stoi(v);
    else if (k == "--threads") o.threads = std::stoi(v);
    else if (k == "--op") o.op = v;
    else if (k == "--pattern") o.pattern = v;
    else if (k == "--warmup") o.warmup = std::stod(v);
    else if (k == "--duration") o.duration = std::stod(v);
    else if (k == "--port") o.port = std::stoi(v);
    else if (k == "--gid") o.gid = std::stoi(v);
    else if (k == "--buf") o.buf = std::stoull(v);
    else {
      fprintf(stderr, "unknown option %s\n%s", k.c_str(), kUsage);
      return 2;
    }
  }
  bool ok = !o.dev.empty() && o.qps > 0 && o.qps < (1 << 20) && o.size > 0 && o.window > 0 &&
            o.threads > 0 && size_t(o.size) * o.threads <= o.buf &&
            (o.op == "write" || o.op == "read") && (o.pattern == "rr" || o.pattern == "rand");
  if (ok && o.role == "target") return RunTarget(o);
  if (ok && o.role == "initiator" && !o.targets.empty()) return RunInitiator(o);
  fputs(kUsage, stderr);
  return 2;
}
