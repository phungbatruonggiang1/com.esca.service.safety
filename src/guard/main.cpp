// esca-guardd: the protection level, and a decision on every hardware write
// (SDD-72). D-Bus: vn.sparc.esca.Guard1.

#include <algorithm>
#include <chrono>
#include <deque>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <pwd.h>
#include <random>
#include <sstream>

#include <nlohmann/json.hpp>

#include <esca/core/core.hpp>

#include "policy.hpp"
#include "rules.hpp"

using namespace esca;
using namespace esca::guard;
namespace fs = std::filesystem;

namespace {

double monotonicS()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string readFile(const fs::path &p)
{
    std::ifstream in(p);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

std::vector<Rule> loadRules(const std::vector<std::string> &dirs)
{
    std::map<std::string, fs::path> files; // later directories override same file names
    for (const auto &d : dirs) {
        std::error_code ec;
        for (const auto &e : fs::directory_iterator(d, ec))
            if (e.path().extension() == ".json")
                files[e.path().filename().string()] = e.path();
    }
    std::vector<Rule> rules;
    for (const auto &[name, path] : files) {
        auto r = parseRules(readFile(path));
        rules.insert(rules.end(), r.begin(), r.end());
    }
    return rules;
}

std::string randomToken()
{
    static std::mt19937_64 rng { std::random_device {}() };
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(rng()));
    return buf;
}

} // namespace

int main(int argc, char **argv)
try {
    Service svc({ "guard", "vn.sparc.esca.Guard1" }, argc, argv);
    const auto &cfg = svc.config();
    auto &bus = svc.bus();

    std::vector<std::string> ruleDirs { "/usr/share/esca/guard/rules.d", "/etc/esca/guard/rules.d" };
    if (auto extra = cfg.find("guard.rules_dir"))
        ruleDirs = { *extra };
    LevelEngine engine(loadRules(ruleDirs));
    // The site policy wins; the shipped one applies until there is one.
    const auto defaultPolicy = [] {
        return std::string(fs::exists("/etc/esca/guard/policy.json") ? "/etc/esca/guard/policy.json"
                                                                     : "/usr/share/esca/guard/policy.json");
    };
    const std::string policyFile = cfg.get("guard.policy", defaultPolicy());
    Policy policy = fs::exists(policyFile) ? Policy::parse(readFile(policyFile)) : Policy {};
    const auto callers = cfg.section("callers"); // unix user → caller name
    const bool simulateAllowed = cfg.getBool("guard.simulate", false);
    const bool l3Shutdown = cfg.getBool("guard.l3_shutdown", true);
    const long countdownS = cfg.getInt("guard.l3_countdown_s", 60);
    const long confirmS = cfg.getInt("guard.confirm_timeout_s", 30);
    const double staleS = cfg.getDouble("guard.metrics_stale_s", 10);
    ESCA_INFO("%zu policy entries from %s", policy.size(), policyFile.c_str());

    std::map<std::string, double> metrics, simulated;
    double lastMetrics = monotonicS();
    std::map<std::string, std::string> vehicle;
    std::map<std::string, std::deque<double>> failures; // service → failure times
    int previous = 0;
    bool l3Started = false;
    struct Pending {
        std::string token;
        double since;
    };
    std::map<uint32_t, Pending> pending; // notification id → token

    auto object = sdbus::createObject(bus, svc.objectPath());
    const auto iface = svc.interfaceName();

    auto proxy = [&](const char *name) {
        std::string path = std::string("/") + name;
        for (char &c : path)
            if (c == '.')
                c = '/';
        return sdbus::createProxy(bus, sdbus::ServiceName { name }, sdbus::ObjectPath { path });
    };
    auto health = proxy("vn.sparc.esca.Health1");
    auto vehicleProxy = proxy("vn.sparc.esca.Vehicle1");
    auto notify = proxy("vn.sparc.esca.Notification1");
    auto logd = proxy("vn.sparc.esca.Log1");
    auto power = proxy("vn.sparc.esca.Power1");

    auto logEvent = [&](const std::string &kind, const nlohmann::json &data) {
        try {
            logd->callMethod("Append").onInterface("vn.sparc.esca.Log1").withArguments(std::string("guard"), kind, data.dump()).dontExpectReply();
        } catch (const sdbus::Error &) {
        }
    };
    auto post = [&](const std::string &level, const std::string &kind, const std::string &title, const std::string &body,
                    std::vector<std::string> actions, uint32_t timeoutMs, std::map<std::string, sdbus::Variant> hints,
                    std::function<void(uint32_t)> done) {
        try {
            notify->callMethodAsync("Notify")
                .onInterface("vn.sparc.esca.Notification1")
                .withArguments(std::string("guard"), level, kind, title, body, actions, timeoutMs, hints)
                .uponReplyInvoke([done](std::optional<sdbus::Error> e, uint32_t id) {
                    if (!e && done)
                        done(id);
                });
        } catch (const sdbus::Error &e) {
            ESCA_WARN("cannot post a notification: %s", e.getMessage().c_str());
        }
    };

    auto startL3 = [&](const std::string &reason) {
        if (l3Started)
            return;
        l3Started = true;
        ESCA_EVENT(log::Level::Error, "l3", "L3: %s; shutting down in %ld s", reason.c_str(), countdownS);
        try {
            logd->callMethod("Flush").onInterface("vn.sparc.esca.Log1").dontExpectReply();
        } catch (const sdbus::Error &) {
        }
        post("error", "alert", "Protecting the board", reason + ". The board shuts down to protect itself.", {},
             static_cast<uint32_t>(countdownS * 1000), {}, nullptr);
        auto remaining = std::make_shared<long>(countdownS);
        svc.every(std::chrono::seconds(1), [&, remaining, reason] {
            if (*remaining < 0)
                return;
            object->emitSignal("Countdown").onInterface(iface).withArguments(static_cast<uint32_t>(*remaining), reason);
            if (*remaining == 0 && l3Shutdown) {
                try {
                    power->callMethod("Shutdown").onInterface("vn.sparc.esca.Power1").withArguments("L3: " + reason).dontExpectReply();
                } catch (const sdbus::Error &e) {
                    ESCA_ERROR("cannot ask esca-powerd to shut down: %s", e.getMessage().c_str());
                }
            }
            --*remaining;
        });
    };

    auto evaluate = [&] {
        auto input = metrics;
        for (const auto &[k, v] : simulated)
            input[k] = v;
        const double t = monotonicS();
        bool changed = engine.update(input, t);
        int level = engine.level();
        auto reasons = engine.reasons();
        if (simulated.empty() && t - lastMetrics > staleS && level < 1) {
            level = 1;
            reasons.push_back("no metrics from esca-healthd");
        }
        changed = changed || level != previous;
        if (!changed)
            return;
        if (level != previous) {
            ESCA_EVENT(level > previous ? log::Level::Warning : log::Level::Info, "level", "level L%d → L%d", previous, level);
            logEvent("level", { { "level", level }, { "previous", previous }, { "reasons", reasons } });
            object->emitSignal("LevelChanged").onInterface(iface).withArguments(static_cast<uint32_t>(level),
                                                                                static_cast<uint32_t>(previous), reasons);
        }
        previous = level;
        if (level == 3)
            startL3(reasons.empty() ? "protection" : reasons.front());
    };

    health->uponSignal("Metrics").onInterface("vn.sparc.esca.Health1").call(
        [&](const std::map<std::string, sdbus::Struct<double, uint64_t>> &m) {
            metrics.clear();
            for (const auto &[k, v] : m)
                metrics[k] = std::get<0>(v);
            lastMetrics = monotonicS();
        });
    health->uponSignal("ServiceStateChanged").onInterface("vn.sparc.esca.Health1").call(
        [&](const std::string &name, const std::string &state, const std::string &) {
            if (state != "failed")
                return;
            auto &q = failures[name];
            const double t = monotonicS();
            q.push_back(t);
            while (!q.empty() && t - q.front() > 300)
                q.pop_front();
            const auto critical = cfg.getList("guard.critical_services");
            if (q.size() >= 3 && std::find(critical.begin(), critical.end(), name) != critical.end()) {
                engine.force(3, name + " failed 3 times in 5 min");
                evaluate();
            }
        });
    vehicleProxy->uponSignal("Changed").onInterface("vn.sparc.esca.Vehicle1").call(
        [&](const std::string &name, const sdbus::Variant &value, uint64_t) {
            try {
                if (name == "ignition")
                    vehicle["ignition"] = value.get<bool>() ? "on" : "off";
                else if (name == "speed_kmh")
                    vehicle["moving"] = value.get<double>() > 3.0 ? "yes" : "no";
            } catch (const sdbus::Error &) {
            }
        });
    notify->uponSignal("ActionInvoked").onInterface("vn.sparc.esca.Notification1").call(
        [&](uint32_t id, int32_t index, const std::string &action) {
            const auto it = pending.find(id);
            if (it == pending.end())
                return;
            const bool allowed = index == 0;
            logEvent("confirm", { { "token", it->second.token }, { "allowed", allowed }, { "by", action } });
            object->emitSignal("Confirmed").onInterface(iface).withArguments(it->second.token, allowed, action);
            pending.erase(it);
        });

    object->addVTable(
        sdbus::registerMethod("GetLevel").implementedAs([&] {
            return std::make_tuple(static_cast<uint32_t>(previous), engine.reasons());
        }),
        sdbus::registerMethod("RequestAction")
            .implementedAs([&](const std::string &claimed, const std::string &action, const std::string &target,
                               const std::map<std::string, sdbus::Variant> &args) {
                // The caller is who the bus says it is, when a mapping exists.
                std::string caller = claimed;
                if (!callers.empty()) {
                    const uid_t uid = object->getCurrentlyProcessedMessage().getCredsUid();
                    if (uid != 0) {
                        const passwd *pw = getpwuid(uid);
                        const auto it = pw ? callers.find(pw->pw_name) : callers.end();
                        caller = it == callers.end() ? std::string("unknown") : it->second;
                    }
                }
                std::string cls = "unknown";
                if (const auto it = args.find("class"); it != args.end())
                    try {
                        cls = it->second.get<std::string>();
                    } catch (const sdbus::Error &) {
                    }
                const Verdict v = policy.judge(caller, action, cls, previous, vehicle);
                std::string token;
                if (v.decision == "confirm") {
                    token = randomToken();
                    const std::string what = action + " " + target;
                    post("warning", "alert", "Allow " + caller + " to act?", what, { "Allow", "Deny" },
                         static_cast<uint32_t>(confirmS * 1000), { { "ask", sdbus::Variant(true) } },
                         [&, token](uint32_t id) { pending[id] = { token, monotonicS() }; });
                }
                if (v.decision != "allow")
                    logEvent(v.decision == "deny" ? "deny" : "confirm",
                             { { "caller", caller }, { "action", action }, { "target", target }, { "class", cls },
                               { "reason", v.reason }, { "token", token } });
                return std::make_tuple(v.decision, v.reason, token);
            }),
        sdbus::registerMethod("ListInterlocks").implementedAs([&] {
            return std::vector<sdbus::Struct<std::string, std::string, bool>> {
                { "ignition", vehicle.count("ignition") ? vehicle.at("ignition") : "unknown", vehicle.count("ignition") > 0 },
                { "moving", vehicle.count("moving") ? vehicle.at("moving") : "unknown", vehicle.count("moving") > 0 },
            };
        }),
        sdbus::registerMethod("Simulate").implementedAs([&](const std::map<std::string, double> &m) {
            if (!simulateAllowed)
                error::raise(error::Denied, "simulation is disabled (guard.simulate)");
            simulated = m;
            evaluate();
            return static_cast<uint32_t>(previous);
        }),
        sdbus::registerSignal("LevelChanged").withParameters<uint32_t, uint32_t, std::vector<std::string>>(),
        sdbus::registerSignal("Confirmed").withParameters<std::string, bool, std::string>(),
        sdbus::registerSignal("Countdown").withParameters<uint32_t, std::string>())
        .forInterface(iface);

    svc.every(std::chrono::seconds(1), [&] {
        evaluate();
        // Asks nobody answered are refusals.
        const double t = monotonicS();
        for (auto it = pending.begin(); it != pending.end();) {
            if (t - it->second.since > confirmS) {
                logEvent("confirm", { { "token", it->second.token }, { "allowed", false }, { "by", "timeout" } });
                object->emitSignal("Confirmed").onInterface(iface).withArguments(it->second.token, false, std::string("timeout"));
                it = pending.erase(it);
            } else {
                ++it;
            }
        }
    });
    svc.onReload([&](const Config &next, std::string &error) {
        try {
            const std::string file = next.get("guard.policy", defaultPolicy());
            policy = fs::exists(file) ? Policy::parse(readFile(file)) : Policy {};
            return true;
        } catch (const std::exception &e) {
            error = e.what();
            return false;
        }
    });
    return svc.run();
} catch (const std::exception &e) {
    std::fprintf(stderr, "esca-guardd: fatal: %s\n", e.what());
    return 1;
}
