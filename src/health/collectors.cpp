#include "collectors.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace esca::health {
namespace {

bool readText(const fs::path &p, std::string &out)
{
    std::ifstream in(p);
    if (!in)
        return false;
    std::getline(in, out);
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back())))
        out.pop_back();
    return true;
}

bool readNumber(const fs::path &p, double &out)
{
    std::string s;
    if (!readText(p, s))
        return false;
    try {
        out = std::stod(s);
        return true;
    } catch (...) {
        return false;
    }
}

std::string lower(std::string s)
{
    for (char &c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string metricName(std::string s)
{
    s = lower(s);
    for (char &c : s)
        if (!std::isalnum(static_cast<unsigned char>(c)))
            c = '_';
    return s;
}

} // namespace

Metrics readThermal(const std::string &root)
{
    Metrics m;
    std::error_code ec;
    for (const auto &e : fs::directory_iterator(fs::path(root) / "sys/class/thermal", ec)) {
        const std::string n = e.path().filename().string();
        if (n.rfind("thermal_zone", 0) != 0)
            continue;
        std::string type;
        double milli = 0;
        if (!readText(e.path() / "type", type) || !readNumber(e.path() / "temp", milli))
            continue;
        const auto dash = type.rfind("-thermal");
        if (dash != std::string::npos)
            type = type.substr(0, dash);
        m[metricName(type) + "_c"] = milli / 1000.0;
    }
    return m;
}

Metrics readPower(const std::string &root)
{
    Metrics m;
    std::error_code ec;
    for (const auto &h : fs::directory_iterator(fs::path(root) / "sys/class/hwmon", ec)) {
        for (int i = 1; i <= 8; ++i) {
            std::string label;
            double mv = 0, ma = 0;
            const std::string idx = std::to_string(i);
            if (!readText(h.path() / ("in" + idx + "_label"), label))
                continue;
            if (!readNumber(h.path() / ("in" + idx + "_input"), mv) || !readNumber(h.path() / ("curr" + idx + "_input"), ma))
                continue;
            m[metricName(label) + "_mw"] = mv * ma / 1000.0;
        }
    }
    return m;
}

Metrics readMemory(const std::string &root)
{
    Metrics m;
    std::ifstream in(fs::path(root) / "proc/meminfo");
    std::string key;
    double kb = 0;
    std::string unit;
    while (in >> key >> kb) {
        std::getline(in, unit);
        if (key == "MemTotal:")
            m["mem_total_mb"] = kb / 1024.0;
        else if (key == "MemAvailable:")
            m["mem_free_mb"] = kb / 1024.0;
    }
    std::ifstream psi(fs::path(root) / "proc/pressure/memory");
    std::string line;
    while (std::getline(psi, line)) {
        if (line.rfind("some ", 0) != 0)
            continue;
        const auto p = line.find("avg10=");
        if (p != std::string::npos)
            m["psi_mem_some_pct"] = std::stod(line.substr(p + 6));
    }
    return m;
}

Metrics readGpu(const std::string &root, const std::string &gpuLoadPath)
{
    Metrics m;
    double load = 0;
    if (!gpuLoadPath.empty() && readNumber(fs::path(root) / gpuLoadPath, load))
        m["gpu_load_pct"] = load / 10.0;
    return m;
}

Metrics CpuLoad::read(const std::string &root)
{
    Metrics m;
    std::ifstream in(fs::path(root) / "proc/stat");
    std::string cpu;
    in >> cpu;
    if (cpu != "cpu")
        return m;
    std::uint64_t v, total = 0, idle = 0;
    for (int i = 0; i < 10 && in >> v; ++i) {
        total += v;
        if (i == 3 || i == 4) // idle, iowait
            idle += v;
    }
    if (primed_ && total > lastTotal_) {
        const double busy = 1.0 - double(idle - lastIdle_) / double(total - lastTotal_);
        m["cpu_load_pct"] = std::clamp(busy * 100.0, 0.0, 100.0);
    }
    lastIdle_ = idle;
    lastTotal_ = total;
    primed_ = true;
    return m;
}

} // namespace esca::health
