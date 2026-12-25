#include "power_model.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <regex>
#include <sstream>

namespace esca::power {

std::vector<Mode> parseNvpmodelConf(const std::string &text)
{
    static const std::regex re(R"(<\s*POWER_MODEL\s+ID\s*=\s*(\d+)\s+NAME\s*=\s*([^\s>]+)\s*>)");
    std::vector<Mode> modes;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), re); it != std::sregex_iterator(); ++it)
        modes.push_back({ static_cast<unsigned>(std::stoul((*it)[1].str())), (*it)[2].str() });
    return modes;
}

std::string parseNvpmodelQuery(const std::string &text)
{
    static const std::regex re(R"(NV Power Mode:\s*(\S+))");
    std::smatch m;
    return std::regex_search(text, m, re) ? m[1].str() : std::string();
}

bool needsReboot(const std::string &output)
{
    std::string lower;
    for (char c : output)
        lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return lower.find("reboot") != std::string::npos;
}

BudgetBroker::BudgetBroker(unsigned totalPct, std::vector<std::string> priority)
    : total_(totalPct), priority_(std::move(priority))
{
}

std::map<std::string, unsigned> BudgetBroker::recompute()
{
    std::vector<std::string> order;
    for (const auto &p : priority_)
        if (requested_.count(p))
            order.push_back(p);
    for (const auto &c : order_)
        if (requested_.count(c))
            order.push_back(c);
    unsigned left = static_cast<unsigned>(std::floor(total_ * scale_));
    std::map<std::string, unsigned> next;
    for (const auto &c : order) {
        const unsigned g = std::min(requested_[c], left);
        next[c] = g;
        left -= g;
    }
    std::map<std::string, unsigned> changed;
    for (const auto &[c, g] : next)
        if (!granted_.count(c) || granted_[c] != g)
            changed[c] = g;
    for (const auto &[c, g] : granted_)
        if (!next.count(c))
            changed[c] = 0;
    granted_ = std::move(next);
    return changed;
}

std::map<std::string, unsigned> BudgetBroker::setScale(double scale)
{
    scale_ = std::clamp(scale, 0.0, 1.0);
    return recompute();
}

std::map<std::string, unsigned> BudgetBroker::request(const std::string &client, unsigned pct)
{
    if (std::find(priority_.begin(), priority_.end(), client) == priority_.end() &&
        std::find(order_.begin(), order_.end(), client) == order_.end())
        order_.push_back(client);
    requested_[client] = std::min(pct, 100u);
    return recompute();
}

std::map<std::string, unsigned> BudgetBroker::release(const std::string &client)
{
    requested_.erase(client);
    return recompute();
}

unsigned BudgetBroker::granted(const std::string &client) const
{
    const auto it = granted_.find(client);
    return it == granted_.end() ? 0 : it->second;
}

} // namespace esca::power
