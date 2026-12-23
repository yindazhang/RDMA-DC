// NIC hardware counters from sysfs.
#pragma once

#include <cstdint>
#include <map>
#include <string>

using Counters = std::map<std::string, uint64_t>;

Counters ReadCounters(const std::string& dev);

// Counters that changed, as a JSON object.
std::string CounterDelta(const Counters& a, const Counters& b);
