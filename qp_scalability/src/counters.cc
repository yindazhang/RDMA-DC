#include "counters.h"

#include <dirent.h>

#include <cstring>
#include <fstream>
#include <sstream>

Counters ReadCounters(const std::string& dev) {
  Counters m;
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

std::string CounterDelta(const Counters& a, const Counters& b) {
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
