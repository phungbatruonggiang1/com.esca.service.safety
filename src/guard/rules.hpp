// Protection levels from rules, with hysteresis (SDD-72 §5.2).
//
// A rule asks for a level while its `enter` condition holds. It stops asking
// only when its `exit` condition has held continuously for `hold_s`. The
// board's level is the highest level asked. L3 latches until reboot.
//
// Conditions: "<metric> <op> <number>" or "rate(<metric>) <op> <number>"
// (change per minute over the last minute); op is >, >=, <, <=, ==.

#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace esca::guard {

struct Condition {
    std::string metric;
    bool rate = false;
    std::string op;
    double value = 0;

    /// Throws std::invalid_argument on a malformed text.
    static Condition parse(const std::string &text);
};

struct Rule {
    std::string id;
    int level = 1;
    Condition enter;
    std::optional<Condition> exit; ///< default: not(enter)
    double holdS = 60;
};

/// Rules from a JSON array (one file of rules.d).
std::vector<Rule> parseRules(const std::string &json);

class LevelEngine {
public:
    explicit LevelEngine(std::vector<Rule> rules);

    /// Feeds one set of metrics at monotonic time `t` (seconds). Returns true
    /// when the level or the reasons changed.
    bool update(const std::map<std::string, double> &metrics, double t);

    int level() const { return level_; }
    const std::vector<std::string> &reasons() const { return reasons_; }

    /// For tests and Guard1.Simulate: forces a level (L3 latches as usual).
    void force(int level, const std::string &reason);

private:
    struct State {
        bool active = false;
        std::optional<double> exitSince;
    };
    bool holds(const Condition &c, const std::map<std::string, double> &m, double t, bool &known) const;

    std::vector<Rule> rules_;
    std::vector<State> state_;
    std::map<std::string, std::deque<std::pair<double, double>>> samples_; // metric → (t, value), last 60 s
    int level_ = 0;
    std::vector<std::string> reasons_;
    bool latched_ = false;
    std::string forcedReason_;
    int forced_ = 0;
};

} // namespace esca::guard
