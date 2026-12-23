// TCP control channel: connection setup and barriers, no data path.
#pragma once

#include <infiniband/verbs.h>

#include <cstddef>
#include <cstdint>
#include <string>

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

void SendAll(int fd, const void* p, size_t n);
void RecvAll(int fd, void* p, size_t n);
int Listen(int port);
int Accept(int listen_fd);
int Connect(const std::string& host, int port);  // retries while the target starts
