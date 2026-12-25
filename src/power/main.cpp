// esca-powerd: power modes, clock caps, GPU budgets and orderly shutdown
// (SDD-74). D-Bus: vn.sparc.esca.Power1.

#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <pwd.h>
#include <sstream>

#include <esca/core/core.hpp>

#include "power_model.hpp"

using namespace esca;
using namespace esca::power;
namespace fs = std::filesystem;

namespace {

std::string readFile(const std::string &p)
{
    std::ifstream in(p);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

/// Runs a shell command and returns its output and exit status.
std::pair<int, std::string> run(const std::string &cmd)
{
    std::string out;
    FILE *p = ::popen((cmd + " 2>&1").c_str(), "r");
    if (!p)
        return { -1, "cannot start: " + cmd };
    std::array<char, 512> buf {};
    while (std::fgets(buf.data(), buf.size(), p))
        out += buf.data();
    const int status = ::pclose(p);
    return { WIFEXITED(status) ? WEXITSTATUS(status) : -1, out };
}

bool writeValue(const fs::path &p, const std::string &value)
{
    std::ofstream out(p);
    out << value;
    return static_cast<bool>(out);
}

} // namespace

int main(int argc, char **argv)
try {
    Service svc({ "power", "vn.sparc.esca.Power1" }, argc, argv);
    const auto &cfg = svc.config();
    auto &bus = svc.bus();

    const std::string root = cfg.get("source.root", "/");
    const std::string confFile = cfg.get("modes.conf", (fs::path(root) / "etc/nvpmodel.conf").string());
    const std::string queryCmd = cfg.get("modes.query_cmd", "nvpmodel -q");
    const std::string setCmd = cfg.get("modes.set_cmd", "echo no | nvpmodel -m %ID%");
    const std::string normalMode = cfg.get("modes.normal", "");
    const std::string l2Mode = cfg.get("modes.l2", "");
    const std::string poweroffCmd = cfg.get("shutdown.poweroff_cmd", "systemctl poweroff");
    const std::string rebootCmd = cfg.get("shutdown.reboot_cmd", "systemctl reboot");
    const long prepareS = cfg.getInt("shutdown.prepare_s", 10);
    const long holdS = cfg.getInt("ignition.hold_s", 300);
    const auto trusted = cfg.getList("authority.trusted_users"); // may change modes without asking the guard
    const std::string gpuMaxFreq = cfg.get("caps.gpu_max_freq", "sys/class/devfreq/17000000.gpu/max_freq");

    std::vector<Mode> modes = parseNvpmodelConf(readFile(confFile));
    if (modes.empty())
        ESCA_WARN("no power modes in %s", confFile.c_str());
    bool pendingReboot = false;
    BudgetBroker broker(static_cast<unsigned>(cfg.getInt("budget.total_pct", 90)), cfg.getList("budget.priority"));
    bool shuttingDown = false;
    int ignitionGeneration = 0;

    auto object = sdbus::createObject(bus, svc.objectPath());
    const auto iface = svc.interfaceName();
    GuardClient guard(bus);
    auto logd = sdbus::createProxy(bus, sdbus::ServiceName { "vn.sparc.esca.Log1" }, sdbus::ObjectPath { "/vn/sparc/esca/Log1" });

    auto emitBudgets = [&](const std::map<std::string, unsigned> &changed) {
        for (const auto &[client, g] : changed)
            object->emitSignal("BudgetChanged").onInterface(iface).withArguments(client, static_cast<uint32_t>(g));
    };
    auto currentMode = [&] { return parseNvpmodelQuery(run(queryCmd).second); };
    auto setMode = [&](const std::string &name) {
        const auto it = std::find_if(modes.begin(), modes.end(), [&](const Mode &m) { return m.name == name; });
        if (it == modes.end())
            error::raise(error::NotFound, "no power mode " + name);
        if (currentMode() == name)
            return;
        std::string cmd = setCmd;
        cmd.replace(cmd.find("%ID%"), 4, std::to_string(it->id));
        const auto [status, out] = run(cmd);
        if (status != 0)
            error::raise(error::Internal, "nvpmodel failed: " + out);
        pendingReboot = needsReboot(out);
        ESCA_EVENT(log::Level::Info, "power-mode", "power mode %s%s", name.c_str(), pendingReboot ? " (after reboot)" : "");
        object->emitSignal("ModeChanged").onInterface(iface).withArguments(name);
    };
    /// Callers other than the guard and trusted users ask the guard first.
    auto authorise = [&](const std::string &action) {
        const uid_t uid = object->getCurrentlyProcessedMessage().getCredsUid();
        const passwd *pw = getpwuid(uid);
        const std::string user = pw ? pw->pw_name : std::to_string(uid);
        if (uid == 0 || std::find(trusted.begin(), trusted.end(), user) != trusted.end())
            return;
        const Decision d = guard.check("power:" + user, action, "board", { { "class", sdbus::Variant(std::string("system")) } });
        if (!d.allowed())
            error::raise(error::Denied, d.reason);
    };
    auto shutdown = [&](const std::string &reason, bool reboot) {
        if (shuttingDown) {
            ESCA_WARN("shutdown already in progress; ignoring \"%s\"", reason.c_str());
            return;
        }
        shuttingDown = true;
        ESCA_EVENT(log::Level::Warning, "shutdown", "%s in %ld s: %s", reboot ? "reboot" : "power off", prepareS, reason.c_str());
        object->emitSignal("PrepareForShutdown").onInterface(iface).withArguments(reason, static_cast<uint32_t>(prepareS));
        svc.after(std::chrono::seconds(prepareS), [&, reboot] {
            try {
                logd->callMethod("Flush").onInterface("vn.sparc.esca.Log1").withTimeout(std::chrono::seconds(2)).dontExpectReply();
            } catch (const sdbus::Error &) {
            }
            const auto [status, out] = run(reboot ? rebootCmd : poweroffCmd);
            if (status != 0)
                ESCA_ERROR("shutdown command failed: %s", out.c_str());
        });
    };

    object->addVTable(
        sdbus::registerMethod("ListModes").implementedAs([&] {
            std::vector<sdbus::Struct<uint32_t, std::string>> out;
            for (const auto &m : modes)
                out.emplace_back(m.id, m.name);
            return out;
        }),
        sdbus::registerMethod("GetMode").implementedAs([&] { return std::make_tuple(currentMode(), pendingReboot); }),
        sdbus::registerMethod("SetMode").implementedAs([&](const std::string &name) {
            authorise("mode");
            setMode(name);
        }),
        sdbus::registerMethod("SetCap").implementedAs([&](const std::string &domain, uint32_t mhz) {
            authorise("mode");
            if (domain == "cpu") {
                std::error_code ec;
                for (const auto &e : fs::directory_iterator(fs::path(root) / "sys/devices/system/cpu/cpufreq", ec))
                    if (!writeValue(e.path() / "scaling_max_freq", std::to_string(mhz * 1000)))
                        error::raise(error::Internal, "cannot write " + (e.path() / "scaling_max_freq").string());
            } else if (domain == "gpu") {
                if (!writeValue(fs::path(root) / gpuMaxFreq, std::to_string(uint64_t(mhz) * 1000000)))
                    error::raise(error::Internal, "cannot write " + gpuMaxFreq);
            } else {
                error::raise(error::InvalidArgument, "domain must be cpu or gpu (EMC follows the power mode)");
            }
            ESCA_INFO("%s capped at %u MHz", domain.c_str(), mhz);
        }),
        sdbus::registerMethod("ClearCaps").implementedAs([&] {
            authorise("mode");
            std::error_code ec;
            for (const auto &e : fs::directory_iterator(fs::path(root) / "sys/devices/system/cpu/cpufreq", ec)) {
                std::string max;
                std::ifstream(e.path() / "cpuinfo_max_freq") >> max;
                if (!max.empty())
                    writeValue(e.path() / "scaling_max_freq", max);
            }
        }),
        sdbus::registerMethod("RequestBudget").implementedAs([&](const std::string &client, uint32_t pct) {
            emitBudgets(broker.request(client, pct));
            return static_cast<uint32_t>(broker.granted(client));
        }),
        sdbus::registerMethod("ReleaseBudget").implementedAs([&](const std::string &client) {
            emitBudgets(broker.release(client));
        }),
        sdbus::registerMethod("GetBudgets").implementedAs([&] {
            std::vector<sdbus::Struct<std::string, uint32_t, uint32_t>> out;
            for (const auto &[c, r] : broker.requests())
                out.emplace_back(c, r, broker.granted(c));
            return out;
        }),
        sdbus::registerMethod("Shutdown").implementedAs([&](const std::string &reason) {
            authorise("shutdown");
            shutdown(reason, false);
        }),
        sdbus::registerMethod("Restart").implementedAs([&](const std::string &reason) {
            authorise("shutdown");
            shutdown(reason, true);
        }),
        sdbus::registerSignal("ModeChanged").withParameters<std::string>(),
        sdbus::registerSignal("BudgetChanged").withParameters<std::string, uint32_t>(),
        sdbus::registerSignal("PrepareForShutdown").withParameters<std::string, uint32_t>())
        .forInterface(iface);

    // The level sets the mode and the budget scale (SDD-74 §5.2).
    const double l1Scale = cfg.getDouble("budget.l1_scale", 0.9), l2Scale = cfg.getDouble("budget.l2_scale", 0.5);
    LevelWatcher levels(bus, [&](int level, int, const std::vector<std::string> &) {
        emitBudgets(broker.setScale(level <= 0 ? 1.0 : level == 1 ? l1Scale : level == 2 ? l2Scale : 0.0));
        try {
            if (level == 2 && !l2Mode.empty())
                setMode(l2Mode);
            else if (level <= 1 && !normalMode.empty())
                setMode(normalMode);
        } catch (const sdbus::Error &e) {
            ESCA_ERROR("cannot follow level L%d: %s", level, e.getMessage().c_str());
        }
    });

    // Ignition off for hold_s shuts the board down; ignition on cancels it.
    auto vehicle = sdbus::createProxy(bus, sdbus::ServiceName { "vn.sparc.esca.Vehicle1" }, sdbus::ObjectPath { "/vn/sparc/esca/Vehicle1" });
    vehicle->uponSignal("Changed").onInterface("vn.sparc.esca.Vehicle1").call(
        [&](const std::string &name, const sdbus::Variant &value, uint64_t) {
            if (name != "ignition")
                return;
            bool on = true;
            try {
                on = value.get<bool>();
            } catch (const sdbus::Error &) {
                return;
            }
            const int generation = ++ignitionGeneration;
            if (on || holdS <= 0)
                return;
            ESCA_INFO("ignition off: shutting down in %ld s unless it comes back", holdS);
            svc.after(std::chrono::seconds(holdS), [&, generation] {
                if (generation == ignitionGeneration)
                    shutdown("ignition off", false);
            });
        });

    return svc.run();
} catch (const std::exception &e) {
    std::fprintf(stderr, "esca-powerd: fatal: %s\n", e.what());
    return 1;
}
