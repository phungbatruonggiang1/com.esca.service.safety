// Who may do what, at which level, under which vehicle conditions (SDD-72).
//
// policy.json is an array of entries, first match wins:
//
//   {"caller": "iot", "action": "bus.write", "class": "actuator",
//    "levels": [0, 1], "decision": "allow", "require": {"ignition": "off"}}
//
// "*" matches anything. No matching entry is a denial. An entry whose level
// or requirement does not hold denies with that reason (it does not fall
// through to later entries: the first entry that names the request owns it).

#pragma once

#include <map>
#include <string>
#include <vector>

namespace esca::guard {

struct PolicyEntry {
    std::string caller = "*", action = "*", cls = "*";
    std::vector<int> levels { 0, 1, 2, 3 };
    std::string decision = "deny"; ///< allow, confirm or deny
    std::map<std::string, std::string> require;
    std::string note;
};

struct Verdict {
    std::string decision; ///< allow, confirm, deny
    std::string reason;
};

class Policy {
public:
    Policy() = default;
    explicit Policy(std::vector<PolicyEntry> entries) : entries_(std::move(entries)) {}

    static Policy parse(const std::string &json);

    /// `vehicle` holds known vehicle facts, e.g. {"ignition": "off", "moving": "no"}.
    Verdict judge(const std::string &caller, const std::string &action, const std::string &cls, int level,
                  const std::map<std::string, std::string> &vehicle) const;

    std::size_t size() const { return entries_.size(); }

private:
    std::vector<PolicyEntry> entries_;
};

} // namespace esca::guard
