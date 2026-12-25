#include "policy.hpp"

#include <algorithm>
#include <stdexcept>

#include <nlohmann/json.hpp>

namespace esca::guard {

Policy Policy::parse(const std::string &text)
{
    const auto j = nlohmann::json::parse(text);
    if (!j.is_array())
        throw std::invalid_argument("policy must be a JSON array");
    std::vector<PolicyEntry> entries;
    for (const auto &e : j) {
        PolicyEntry p;
        p.caller = e.value("caller", "*");
        p.action = e.value("action", "*");
        p.cls = e.value("class", "*");
        if (e.contains("levels"))
            p.levels = e.at("levels").get<std::vector<int>>();
        p.decision = e.at("decision").get<std::string>();
        if (p.decision != "allow" && p.decision != "confirm" && p.decision != "deny")
            throw std::invalid_argument("decision must be allow, confirm or deny");
        if (e.contains("require"))
            p.require = e.at("require").get<std::map<std::string, std::string>>();
        p.note = e.value("note", "");
        entries.push_back(std::move(p));
    }
    return Policy(std::move(entries));
}

Verdict Policy::judge(const std::string &caller, const std::string &action, const std::string &cls, int level,
                      const std::map<std::string, std::string> &vehicle) const
{
    auto match = [](const std::string &pattern, const std::string &value) { return pattern == "*" || pattern == value; };
    for (const auto &e : entries_) {
        if (!match(e.caller, caller) || !match(e.action, action) || !match(e.cls, cls))
            continue;
        if (e.decision == "deny")
            return { "deny", e.note.empty() ? "policy" : e.note };
        if (std::find(e.levels.begin(), e.levels.end(), level) == e.levels.end())
            return { "deny", "level L" + std::to_string(level) };
        for (const auto &[key, want] : e.require) {
            const auto it = vehicle.find(key);
            if (it == vehicle.end())
                return { "deny", "interlock: " + key + " unknown" };
            if (it->second != want)
                return { "deny", "interlock: " + key + " " + it->second };
        }
        return { e.decision, e.note };
    }
    return { "deny", "no policy for " + caller + " " + action + " " + cls };
}

} // namespace esca::guard
