// esca-healthd: measures the board and collects the state of every ESCA
// service (SDD-71). D-Bus: vn.sparc.esca.Health1.

#include <chrono>
#include <cstdio>
#include <map>
#include <set>
#include <tuple>

#include <esca/core/core.hpp>

#include "collectors.hpp"
#include "history.hpp"

using namespace esca;
using namespace esca::health;

namespace {

std::uint64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

struct Sample {
    double value;
    std::uint64_t ts;
};

} // namespace

int main(int argc, char **argv)
try {
    Service svc({ "health", "vn.sparc.esca.Health1" }, argc, argv);
    const auto &cfg = svc.config();
    const std::string root = cfg.get("source.root", "/");
    const std::string gpuLoad = cfg.get("source.gpu_load", "sys/devices/platform/bus@0/17000000.gpu/load");
    const auto normalMs = std::chrono::milliseconds(1000 / std::max(1L, cfg.getInt("rate.normal_hz", 1)));
    const auto watchMs = std::chrono::milliseconds(1000 / std::max(1L, cfg.getInt("rate.watch_hz", 2)));

    std::map<std::string, Sample> latest;
    std::map<std::string, std::tuple<std::string, std::string>> services; // name → state, reason
    std::set<std::string> sources;
    History history;
    CpuLoad cpu;
    int level = 0;

    auto object = sdbus::createObject(svc.bus(), svc.objectPath());
    const auto iface = svc.interfaceName();

    using SnapshotValue = sdbus::Struct<double, uint64_t>;
    auto snapshot = [&] {
        std::map<std::string, SnapshotValue> out;
        for (const auto &[name, s] : latest)
            out[name] = SnapshotValue { s.value, s.ts };
        return out;
    };

    auto collect = [&] {
        const std::uint64_t ts = nowMs();
        Metrics all;
        auto merge = [&](const Metrics &m, const char *source) {
            for (const auto &[k, v] : m) {
                all[k] = v;
                sources.insert(k + "\t" + source);
            }
        };
        merge(readThermal(root), "thermal");
        merge(readPower(root), "hwmon");
        merge(readMemory(root), "memory");
        merge(readGpu(root, gpuLoad), "gpu");
        merge(cpu.read(root), "cpu");
        for (const auto &[k, v] : all)
            latest[k] = { v, ts };
        // A metric that stopped being readable is removed, not repeated.
        for (auto it = latest.begin(); it != latest.end();)
            it = all.count(it->first) ? std::next(it) : latest.erase(it);
        history.add(ts, all);
        object->emitSignal("Metrics").onInterface(iface).withArguments(snapshot());
    };

    object->addVTable(
        sdbus::registerMethod("ListMetrics").implementedAs([&] {
            std::vector<sdbus::Struct<std::string, std::string, std::string>> out;
            for (const auto &entry : sources) {
                const auto tab = entry.find('\t');
                const std::string name = entry.substr(0, tab);
                const std::string unit = name.size() > 2 && name.substr(name.size() - 2) == "_c" ? "°C"
                                         : name.find("_mw") != std::string::npos           ? "mW"
                                         : name.find("_pct") != std::string::npos          ? "%"
                                         : name.find("_mb") != std::string::npos           ? "MB"
                                                                                           : "";
                out.emplace_back(name, unit, entry.substr(tab + 1));
            }
            return out;
        }),
        sdbus::registerMethod("GetSnapshot").implementedAs([&] { return snapshot(); }),
        sdbus::registerMethod("GetHistory").implementedAs([&](const std::string &metric, uint32_t seconds) {
            if (!latest.count(metric))
                error::raise(error::NotFound, "no metric " + metric);
            std::vector<sdbus::Struct<uint64_t, double>> out;
            for (const auto &[ts, v] : history.get(metric, nowMs(), seconds))
                out.emplace_back(ts, v);
            return out;
        }),
        sdbus::registerMethod("ReportService")
            .implementedAs([&](const std::string &name, const std::string &state, const std::string &reason) {
                if (state != "ok" && state != "degraded" && state != "failed")
                    error::raise(error::InvalidArgument, "state must be ok, degraded or failed");
                auto &entry = services[name];
                if (entry == std::make_tuple(state, reason))
                    return;
                entry = { state, reason };
                ESCA_INFO("%s is %s%s%s", name.c_str(), state.c_str(), reason.empty() ? "" : ": ", reason.c_str());
                object->emitSignal("ServiceStateChanged").onInterface(iface).withArguments(name, state, reason);
            }),
        sdbus::registerMethod("GetServices").implementedAs([&] {
            std::vector<sdbus::Struct<std::string, std::string, std::string>> out;
            for (const auto &[name, s] : services)
                out.emplace_back(name, std::get<0>(s), std::get<1>(s));
            return out;
        }),
        sdbus::registerSignal("Metrics").withParameters<std::map<std::string, SnapshotValue>>(),
        sdbus::registerSignal("ServiceStateChanged").withParameters<std::string, std::string, std::string>())
        .forInterface(iface);

    // At L1 and above the board is measured more often (SDD-71 FR02).
    LevelWatcher levels(svc.bus(), [&](int l, int, const std::vector<std::string> &) { level = l; });
    auto lastCollect = std::chrono::steady_clock::now();
    svc.every(watchMs, [&] {
        const auto now = std::chrono::steady_clock::now();
        const auto period = level >= 1 ? watchMs : normalMs;
        if (now - lastCollect + std::chrono::milliseconds(20) < period)
            return;
        lastCollect = now;
        collect();
    });
    collect();
    return svc.run();
} catch (const std::exception &e) {
    std::fprintf(stderr, "esca-healthd: fatal: %s\n", e.what());
    return 1;
}
