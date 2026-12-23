#include "control.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include "common.h"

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

int Accept(int listen_fd) {
  int fd = accept(listen_fd, nullptr, nullptr), one = 1;
  CHECK(fd >= 0, "accept");
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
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
