// Metric history (SDD-71): 1 s points for 10 min, 10 s means for 24 h.

#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace esca::health {

class History {
public:
    explicit History(std::size_t finePoints = 600, std::size_t coarsePoints = 8640, unsigned coarseEvery = 10);

    /// Adds one sample per metric at time `tsMs` (wall clock, milliseconds).
    void add(std::uint64_t tsMs, const std::map<std::string, double> &values);

    /// Points of `metric` newer than now − seconds: fine points when they
    /// cover the span, coarse ones otherwise.
    std::vector<std::pair<std::uint64_t, double>> get(const std::string &metric, std::uint64_t nowMs,
                                                      std::uint32_t seconds) const;

private:
    struct Series {
        std::deque<std::pair<std::uint64_t, double>> fine, coarse;
        double sum = 0;
        unsigned count = 0;
    };
    std::map<std::string, Series> series_;
    std::size_t finePoints_, coarsePoints_;
    unsigned coarseEvery_;
};

} // namespace esca::health
