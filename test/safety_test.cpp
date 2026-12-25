// Tests of the M7 logic that needs no bus.

#include <algorithm>
#include <filesystem>
#include <fstream>

#include "check.hpp"
#include "collectors.hpp"
#include "event_log.hpp"
#include "history.hpp"
#include "policy.hpp"
#include "power_model.hpp"
#include "rules.hpp"

namespace fs = std::filesystem;
using namespace esca;

namespace {
fs::path tempDir(const std::string &name)
{
    const fs::path p = fs::temp_directory_path() / ("esca-safety-" + name);
    fs::remove_all(p);
    fs::create_directories(p);
    return p;
}
void put(const fs::path &p, const std::string &text)
{
    fs::create_directories(p.parent_path());
    std::ofstream(p) << text;
}
const char *kRules = R"([
  {"id": "tj-l1", "level": 1, "enter": "tj_c >= 80", "exit": "tj_c < 76", "hold_s": 60},
  {"id": "tj-rate", "level": 1, "enter": "rate(tj_c) > 3"},
  {"id": "tj-l2", "level": 2, "enter": "tj_c >= 88", "exit": "tj_c < 83", "hold_s": 60},
  {"id": "tj-l3", "level": 3, "enter": "tj_c >= 95"}
])";
} // namespace

TEST("conditions parse and reject nonsense")
{
    const auto c = guard::Condition::parse("rate(tj_c) > 3");
    CHECK(c.rate && c.metric == "tj_c" && c.op == ">" && c.value == 3);
    CHECK(guard::Condition::parse(" psi_mem_some_pct>=20.5 ").value == 20.5);
    CHECK_THROWS(guard::Condition::parse("tj_c >> 3"));
    CHECK_THROWS(guard::Condition::parse("rm -rf"));
}

TEST("level rises at once and falls only after the hold time")
{
    guard::LevelEngine e(guard::parseRules(kRules));
    CHECK(e.level() == 0);
    e.update({ { "tj_c", 70 } }, 0);
    CHECK(e.level() == 0);
    e.update({ { "tj_c", 89 } }, 1);
    CHECK(e.level() == 2);
    e.update({ { "tj_c", 85 } }, 2); // below enter, above exit: stays
    CHECK(e.level() == 2);
    for (int t = 3; t < 62; ++t)
        e.update({ { "tj_c", 82 } }, t); // below exit for 59 s
    CHECK(e.level() == 2);
    e.update({ { "tj_c", 82 } }, 63); // 60 s held
    CHECK(e.level() == 1);            // tj-l1 still active (82 > 76)
}

TEST("no flapping around the threshold")
{
    guard::LevelEngine e(guard::parseRules(kRules));
    int changes = 0, last = 0;
    for (int t = 0; t < 120; ++t) {
        e.update({ { "tj_c", t % 2 ? 87.9 : 88.1 } }, t);
        if (e.level() != last)
            ++changes;
        last = e.level();
    }
    CHECK(changes == 1);
}

TEST("L3 latches")
{
    guard::LevelEngine e(guard::parseRules(kRules));
    e.update({ { "tj_c", 96 } }, 0);
    CHECK(e.level() == 3);
    CHECK(e.reasons().front() == "tj-l3");
    for (int t = 1; t < 400; ++t)
        e.update({ { "tj_c", 50 } }, t);
    CHECK(e.level() == 3);
}

TEST("rate rule needs half a minute of data")
{
    guard::LevelEngine e(guard::parseRules(kRules));
    for (int t = 0; t <= 20; ++t)
        e.update({ { "tj_c", 60.0 + t * 0.1 } }, t); // 6 °C/min but only 20 s
    CHECK(e.level() == 0);
    for (int t = 21; t <= 40; ++t)
        e.update({ { "tj_c", 60.0 + t * 0.1 } }, t);
    CHECK(e.level() == 1);
}

TEST("policy: first match owns the request, levels and interlocks")
{
    const auto p = guard::Policy::parse(R"([
      {"caller": "*", "action": "can.send", "class": "vehicle", "decision": "deny", "note": "vehicle bus is read-only"},
      {"caller": "cloud", "action": "update", "class": "system", "levels": [0], "decision": "allow", "require": {"ignition": "off"}},
      {"caller": "iot", "action": "*", "class": "actuator", "levels": [0, 1], "decision": "allow"},
      {"caller": "llm", "decision": "confirm", "levels": [0, 1]}
    ])");
    std::map<std::string, std::string> parked { { "ignition", "off" } }, driving { { "ignition", "on" } };
    CHECK(p.judge("iot", "bus.write", "actuator", 0, {}).decision == "allow");
    CHECK(p.judge("iot", "bus.write", "actuator", 2, {}).reason == "level L2");
    CHECK(p.judge("cloud", "update", "system", 0, parked).decision == "allow");
    CHECK(p.judge("cloud", "update", "system", 0, driving).reason == "interlock: ignition on");
    CHECK(p.judge("cloud", "update", "system", 0, {}).reason == "interlock: ignition unknown");
    CHECK(p.judge("llm", "iot.command", "actuator", 0, {}).decision == "confirm");
    CHECK(p.judge("iot", "can.send", "vehicle", 0, {}).reason == "vehicle bus is read-only");
    CHECK(p.judge("stranger", "bus.write", "actuator", 0, {}).decision == "deny");
}

TEST("event log chains records and detects an edit")
{
    const auto dir = tempDir("log");
    {
        eventlog::EventLog log({ dir.string(), 4096, 16, { "level" } });
        for (int i = 0; i < 50; ++i)
            log.append("guard", i % 5 ? "info" : "level", R"({"i":)" + std::to_string(i) + "}");
        log.flush();
        CHECK(log.verify().ok);
        CHECK(log.query({}).size() > 0);
        CHECK(log.lastSeq() == 50);
    }
    {
        eventlog::EventLog again({ dir.string(), 4096, 16, {} }); // reopen continues the chain
        again.append("logd", "info", "{}");
        again.flush();
        CHECK(again.lastSeq() == 51);
        CHECK(again.verify().ok);
    }
    // Change one byte of one record.
    std::vector<fs::path> files;
    for (const auto &e : fs::directory_iterator(dir))
        files.push_back(e.path());
    std::sort(files.begin(), files.end());
    std::ifstream in(files.front());
    std::string text((std::istreambuf_iterator<char>(in)), {});
    const auto pos = text.find("\"i\":3}");
    CHECK(pos != std::string::npos);
    text[pos + 4] = '4';
    std::ofstream(files.front()) << text;
    eventlog::EventLog reread({ dir.string(), 4096, 16, {} });
    const auto v = reread.verify();
    CHECK(!v.ok);
    CHECK(v.firstBadSeq == 4);
}

TEST("event log rotates and drops the oldest segment with a record")
{
    const auto dir = tempDir("rotate");
    eventlog::EventLog log({ dir.string(), 1024, 3, {} });
    for (int i = 0; i < 200; ++i)
        log.append("t", "info", R"({"pad":"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"})");
    log.flush();
    std::size_t n = 0;
    for (const auto &e : fs::directory_iterator(dir))
        n += e.is_regular_file();
    CHECK(n <= 3);
    CHECK(log.verify().ok);
    eventlog::Filter f;
    f.kind = "info";
    f.source = "logd";
    CHECK(!log.query(f).empty());
}

TEST("history keeps fine points and coarse means")
{
    health::History h(10, 5, 5);
    for (int i = 0; i < 30; ++i)
        h.add(1000ull * i, { { "x", double(i) } });
    CHECK(h.get("x", 29000, 5).size() == 6);   // fine covers 5 s
    CHECK(h.get("x", 29000, 25).size() == 5);  // coarse for the longer span
    CHECK(h.get("missing", 29000, 5).empty());
}

TEST("collectors read thermal zones, hwmon rails, memory and PSI")
{
    const auto root = tempDir("sysfs");
    put(root / "sys/class/thermal/thermal_zone0/type", "tj-thermal\n");
    put(root / "sys/class/thermal/thermal_zone0/temp", "58250\n");
    put(root / "sys/class/thermal/thermal_zone1/type", "gpu-thermal\n");
    put(root / "sys/class/thermal/thermal_zone1/temp", "55000\n");
    put(root / "sys/class/hwmon/hwmon3/in1_label", "VDD_IN\n");
    put(root / "sys/class/hwmon/hwmon3/in1_input", "5000\n");
    put(root / "sys/class/hwmon/hwmon3/curr1_input", "2840\n");
    put(root / "proc/meminfo", "MemTotal:        7820000 kB\nMemFree: 100 kB\nMemAvailable:    3250000 kB\n");
    put(root / "proc/pressure/memory", "some avg10=12.50 avg60=1.00 avg300=0.00 total=1\nfull avg10=0.00 avg60=0.00 avg300=0.00 total=0\n");
    put(root / "gpu/load", "312\n");
    const auto t = health::readThermal(root.string());
    CHECK(t.at("tj_c") == 58.25 && t.at("gpu_c") == 55.0);
    CHECK(health::readPower(root.string()).at("vdd_in_mw") == 14200.0);
    const auto m = health::readMemory(root.string());
    CHECK(m.at("psi_mem_some_pct") == 12.5);
    CHECK(static_cast<int>(m.at("mem_free_mb")) == 3173);
    CHECK(health::readGpu(root.string(), "gpu/load").at("gpu_load_pct") == 31.2);
    CHECK(health::readGpu(root.string(), "missing").empty());
}

TEST("nvpmodel configuration and query are parsed")
{
    const auto modes = power::parseNvpmodelConf("< POWER_MODEL ID=0 NAME=15W >\nCPU_ONLINE CORE_0 1\n< POWER_MODEL ID=1 NAME=25W >\n<POWER_MODEL ID=2 NAME=MAXN_SUPER>\n");
    CHECK(modes.size() == 3 && modes[1].id == 1 && modes[1].name == "25W" && modes[2].name == "MAXN_SUPER");
    CHECK(power::parseNvpmodelQuery("NV Power Mode: 25W\n1\n") == "25W");
    CHECK(power::needsReboot("Reboot required for changes to take effect"));
}

TEST("GPU budgets follow priority and the level scale")
{
    power::BudgetBroker b(90, { "visiond-adas", "anomalyd", "inferenced", "llmd" });
    CHECK(b.request("llmd", 40).at("llmd") == 40);
    b.request("inferenced", 40);
    const auto c = b.request("visiond-adas", 40); // highest priority takes its share
    CHECK(b.granted("visiond-adas") == 40 && b.granted("inferenced") == 40 && b.granted("llmd") == 10);
    CHECK(c.count("llmd"));
    b.setScale(0.5); // L2: 45 %
    CHECK(b.granted("visiond-adas") == 40 && b.granted("inferenced") == 5 && b.granted("llmd") == 0);
    b.release("visiond-adas");
    CHECK(b.granted("inferenced") == 40 && b.granted("llmd") == 5);
}

int main() { return check::run_all(); }
