// Power modes and GPU budgets (SDD-74), without the bus, for testing.

#pragma once

#include <map>
#include <string>
#include <vector>

namespace esca::power {

struct Mode {
    unsigned id;
    std::string name;
};

/// Modes from /etc/nvpmodel.conf ("< POWER_MODEL ID=0 NAME=15W >").
std::vector<Mode> parseNvpmodelConf(const std::string &text);

/// The mode name from `nvpmodel -q` ("NV Power Mode: 15W").
std::string parseNvpmodelQuery(const std::string &text);

/// Whether nvpmodel's output says the change needs a reboot.
bool needsReboot(const std::string &output);

/// Divides GPU time between clients by priority (SDD-74 §5.2).
class BudgetBroker {
public:
    BudgetBroker(unsigned totalPct, std::vector<std::string> priority);

    /// Sets the scale for the level (1.0 at L0). Returns changed grants.
    std::map<std::string, unsigned> setScale(double scale);

    /// Records a request; returns changed grants (including this client's).
    std::map<std::string, unsigned> request(const std::string &client, unsigned pct);
    std::map<std::string, unsigned> release(const std::string &client);

    unsigned granted(const std::string &client) const;
    const std::map<std::string, unsigned> &requests() const { return requested_; }

private:
    std::map<std::string, unsigned> recompute();

    unsigned total_;
    double scale_ = 1.0;
    std::vector<std::string> priority_;
    std::vector<std::string> order_; ///< arrival order of clients not in priority_
    std::map<std::string, unsigned> requested_, granted_;
};

} // namespace esca::power
