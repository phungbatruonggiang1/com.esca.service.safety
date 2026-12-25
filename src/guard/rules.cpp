#include "rules.hpp"

#include <algorithm>
#include <regex>
#include <stdexcept>

#include <nlohmann/json.hpp>

namespace esca::guard {

Condition Condition::parse(const std::string &text)
{
    static const std::regex re(R"(^\s*(rate\(\s*([A-Za-z0-9_]+)\s*\)|([A-Za-z0-9_]+))\s*(>=|<=|==|>|<)\s*(-?[0-9.]+)\s*$)");
    std::smatch m;
    if (!std::regex_match(text, m, re))
        throw std::invalid_argument("bad condition: " + text);
    Condition c;
    c.rate = m[2].matched;
    c.metric = c.rate ? m[2].str() : m[3].str();
    c.op = m[4].str();
    c.value = std::stod(m[5].str());
    return c;
}

std::vector<Rule> parseRules(const std::string &text)
{
    const auto j = nlohmann::json::parse(text);
    if (!j.is_array())
        throw std::invalid_argument("rules file must be a JSON array");
    std::vector<Rule> rules;
    for (const auto &r : j) {
        Rule rule;
        rule.id = r.at("id").get<std::string>();
        rule.level = r.at("level").get<int>();
        if (rule.level < 1 || rule.level > 3)
            throw std::invalid_argument("rule " + rule.id + ": level must be 1, 2 or 3");
        rule.enter = Condition::parse(r.at("enter").get<std::string>());
        if (r.contains("exit"))
            rule.exit = Condition::parse(r.at("exit").get<std::string>());
        rule.holdS = r.value("hold_s", 60.0);
        rules.push_back(std::move(rule));
    }
    return rules;
}

LevelEngine::LevelEngine(std::vector<Rule> rules) : rules_(std::move(rules)), state_(rules_.size()) {}

bool LevelEngine::holds(const Condition &c, const std::map<std::string, double> &m, double t, bool &known) const
{
    double v = 0;
    known = false;
    if (c.rate) {
        const auto it = samples_.find(c.metric);
        if (it == samples_.end() || it->second.size() < 2)
            return false;
        const auto &first = it->second.front(), &last = it->second.back();
        if (last.first - first.first < 30) // need half a minute of data
            return false;
        v = (last.second - first.second) / (last.first - first.first) * 60.0;
    } else {
        const auto it = m.find(c.metric);
        if (it == m.end())
            return false;
        v = it->second;
    }
    (void)t;
    known = true;
    if (c.op == ">") return v > c.value;
    if (c.op == ">=") return v >= c.value;
    if (c.op == "<") return v < c.value;
    if (c.op == "<=") return v <= c.value;
    return v == c.value;
}

bool LevelEngine::update(const std::map<std::string, double> &metrics, double t)
{
    for (const auto &[k, v] : metrics) {
        auto &q = samples_[k];
        q.emplace_back(t, v);
        while (!q.empty() && t - q.front().first > 60)
            q.pop_front();
    }
    int level = latched_ ? 3 : forced_;
    std::vector<std::pair<int, std::string>> asked; // (level, reason), highest first below
    if (latched_ || forced_)
        asked.emplace_back(level, forcedReason_);
    for (std::size_t i = 0; i < rules_.size(); ++i) {
        const Rule &r = rules_[i];
        State &s = state_[i];
        bool known = false;
        const bool enter = holds(r.enter, metrics, t, known);
        if (enter) {
            s.active = true;
            s.exitSince.reset();
        } else if (s.active) {
            bool exitKnown = false;
            const bool exit = r.exit ? holds(*r.exit, metrics, t, exitKnown) : (known && !enter);
            if (exit && (r.exit ? exitKnown : known)) {
                if (!s.exitSince)
                    s.exitSince = t;
                if (t - *s.exitSince >= r.holdS && r.level < 3) {
                    s.active = false;
                    s.exitSince.reset();
                }
            } else {
                s.exitSince.reset();
            }
        }
        if (s.active) {
            if (r.level != 3 || forcedReason_ != r.id)
                asked.emplace_back(r.level, r.id);
            level = std::max(level, r.level);
            if (r.level == 3) {
                latched_ = true;
                if (forcedReason_.empty())
                    forcedReason_ = r.id;
            }
        }
    }
    std::stable_sort(asked.begin(), asked.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    std::vector<std::string> reasons;
    for (const auto &[l, r] : asked)
        reasons.push_back(r);
    const bool changed = level != level_ || reasons != reasons_;
    level_ = level;
    reasons_ = std::move(reasons);
    return changed;
}

void LevelEngine::force(int level, const std::string &reason)
{
    forced_ = std::clamp(level, 0, 3);
    forcedReason_ = reason;
    if (forced_ == 3)
        latched_ = true;
}

} // namespace esca::guard
