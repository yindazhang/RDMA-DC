// Options and error handling shared by all components.
#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define DIE(...)                                                     \
  do {                                                               \
    fprintf(stderr, "%s:%d: ", __FILE__, __LINE__);                    \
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
