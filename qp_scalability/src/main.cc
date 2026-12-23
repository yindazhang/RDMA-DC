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

#include <unistd.h>

#include <cstdint>
#include <ctime>
#include <sstream>

#include "roles.h"

const char kUsage[] =
    "usage: qp_scale --role target    --dev DEV [--clients N] [common]\n"
    "       qp_scale --role initiator --dev DEV --targets H1[:PORT],H2,.. [--qps N] [--size B]\n"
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
