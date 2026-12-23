#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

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
