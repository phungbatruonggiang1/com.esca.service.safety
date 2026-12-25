#include "history.hpp"

namespace esca::health {

History::History(std::size_t finePoints, std::size_t coarsePoints, unsigned coarseEvery)
    : finePoints_(finePoints), coarsePoints_(coarsePoints), coarseEvery_(coarseEvery)
{
}

void History::add(std::uint64_t tsMs, const std::map<std::string, double> &values)
{
    for (const auto &[name, value] : values) {
        Series &s = series_[name];
        s.fine.emplace_back(tsMs, value);
        if (s.fine.size() > finePoints_)
            s.fine.pop_front();
        s.sum += value;
        if (++s.count == coarseEvery_) {
            s.coarse.emplace_back(tsMs, s.sum / s.count);
            if (s.coarse.size() > coarsePoints_)
                s.coarse.pop_front();
            s.sum = 0;
            s.count = 0;
        }
    }
}

std::vector<std::pair<std::uint64_t, double>> History::get(const std::string &metric, std::uint64_t nowMs,
                                                           std::uint32_t seconds) const
{
    std::vector<std::pair<std::uint64_t, double>> out;
    const auto it = series_.find(metric);
    if (it == series_.end())
        return out;
    const std::uint64_t from = nowMs > std::uint64_t(seconds) * 1000 ? nowMs - std::uint64_t(seconds) * 1000 : 0;
    const auto &fine = it->second.fine;
    const bool fineCovers = !fine.empty() && fine.front().first <= from;
    const auto &src = (fineCovers || it->second.coarse.empty()) ? fine : it->second.coarse;
    for (const auto &p : src)
        if (p.first >= from)
            out.push_back(p);
    return out;
}

} // namespace esca::health
