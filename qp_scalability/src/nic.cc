#include "nic.h"

#include <sys/mman.h>

#include <fstream>

// Prefer a RoCE v2 GID that maps an IPv4 address, else any RoCE v2 GID
// (link-local works because all nodes share one L2 segment).
static int PickGid(ibv_context* ctx, const std::string& dev, int entries) {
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

// By default mlx5 hands a few doorbell registers out to QPs round-robin, so with
// more QPs than registers, threads start to share registers and contend on their
// locks. That would look like a QP-scalability effect. A thread domain gives
// every thread its own register at every QP count.
ibv_pd* MakeThreadPd(const Nic& n) {
  ibv_td_init_attr ta{};
  ibv_td* td = ibv_alloc_td(n.ctx, &ta);
  CHECK(td, "ibv_alloc_td");
  ibv_parent_domain_init_attr pa{};
  pa.pd = n.pd;
  pa.td = td;
  ibv_pd* pd = ibv_alloc_parent_domain(n.ctx, &pa);
  CHECK(pd, "ibv_alloc_parent_domain");
  return pd;
}

ibv_qp* CreateQp(ibv_pd* pd, ibv_cq* cq, int depth) {
  ibv_qp_init_attr ia{};
  ia.send_cq = ia.recv_cq = cq;
  ia.qp_type = IBV_QPT_RC;
  ia.cap.max_send_wr = depth;
  ia.cap.max_recv_wr = 1;
  ia.cap.max_send_sge = ia.cap.max_recv_sge = 1;
  ibv_qp* qp = ibv_create_qp(pd, &ia);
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
