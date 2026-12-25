// What esca-healthd measures (SDD-71). Every collector reads files under a
// root directory ("/" on the board, a fake tree in the tests) and returns
// metrics by name. A source that cannot be read contributes nothing; it never
// contributes a stale or invented value.

#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace esca::health {

using Metrics = std::map<std::string, double>;

/// Thermal zones: "<type without -thermal>_c", e.g. tj-thermal → tj_c.
Metrics readThermal(const std::string &root);

/// INA3221 (and any hwmon with inN_label/inN_input/currN_input): "<label>_mw",
/// e.g. VDD_IN → vdd_in_mw.
Metrics readPower(const std::string &root);

/// Memory: mem_total_mb, mem_free_mb (MemAvailable), psi_mem_some_pct (avg10).
Metrics readMemory(const std::string &root);

/// GPU load in percent from the devfreq/platform "load" file (0–1000), if
/// `gpuLoadPath` (relative to root) exists: gpu_load_pct.
Metrics readGpu(const std::string &root, const std::string &gpuLoadPath);

/// CPU busy share since the previous call: cpu_load_pct.
class CpuLoad {
public:
    Metrics read(const std::string &root);

private:
    std::uint64_t lastIdle_ = 0, lastTotal_ = 0;
    bool primed_ = false;
};

} // namespace esca::health
