#include "event_log.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include <esca/core/sha256.hpp>

namespace fs = std::filesystem;
using nlohmann::json;

namespace esca::eventlog {
namespace {

std::uint64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string segmentName(std::uint64_t firstSeq)
{
    char buf[64];
    std::snprintf(buf, sizeof buf, "events-%012llu.jsonl", static_cast<unsigned long long>(firstSeq));
    return buf;
}

} // namespace

EventLog::EventLog(Options options) : opt_(std::move(options))
{
    fs::create_directories(opt_.dir);
    const auto files = segmentFiles();
    if (!files.empty()) {
        // Continue the chain from the last complete record.
        std::ifstream in(files.back());
        std::string line, last;
        while (std::getline(in, line))
            if (!line.empty())
                last = line;
        if (!last.empty()) {
            try {
                seq_ = json::parse(last).at("seq").get<std::uint64_t>();
                prevHash_ = Sha256::hex(last);
            } catch (...) {
                // A torn last line (power cut mid-write): the chain restarts
                // from the line before, and verify() will name the break.
            }
        }
    }
    openSegment(files.empty());
}

EventLog::~EventLog()
{
    flush();
    if (fd_ >= 0)
        ::close(fd_);
}

std::vector<std::string> EventLog::segmentFiles() const
{
    std::vector<std::string> files;
    std::error_code ec;
    for (const auto &e : fs::directory_iterator(opt_.dir, ec)) {
        const auto n = e.path().filename().string();
        if (n.rfind("events-", 0) == 0 && e.path().extension() == ".jsonl")
            files.push_back(e.path().string());
    }
    std::sort(files.begin(), files.end());
    return files;
}

void EventLog::openSegment(bool fresh)
{
    if (fd_ >= 0)
        ::close(fd_);
    const auto files = segmentFiles();
    current_ = (!fresh && !files.empty()) ? files.back() : (fs::path(opt_.dir) / segmentName(seq_ + 1)).string();
    fd_ = ::open(current_.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (fd_ < 0)
        throw std::runtime_error("cannot open " + current_);
    std::error_code ec;
    currentSize_ = fs::file_size(current_, ec);
}

void EventLog::writeLine(const std::string &line, bool sync)
{
    pending_ += line;
    pending_ += '\n';
    if (sync)
        flush();
}

void EventLog::flush()
{
    if (pending_.empty() || fd_ < 0)
        return;
    const char *p = pending_.data();
    std::size_t left = pending_.size();
    while (left > 0) {
        const ssize_t n = ::write(fd_, p, left);
        if (n < 0)
            throw std::runtime_error("write to " + current_ + " failed");
        p += n;
        left -= static_cast<std::size_t>(n);
    }
    ::fdatasync(fd_);
    currentSize_ += pending_.size();
    pending_.clear();
}

std::uint64_t EventLog::append(const std::string &source, const std::string &kind, const std::string &data,
                               std::uint64_t tsMs)
{
    json payload = json::parse(data); // throws on invalid JSON
    if (currentSize_ + pending_.size() >= opt_.segmentBytes) {
        flush();
        openSegment(true);
        auto files = segmentFiles();
        while (files.size() > opt_.segments) {
            const std::string dropped = fs::path(files.front()).filename().string();
            fs::remove(files.front());
            files.erase(files.begin());
            append("logd", "info", json({ { "dropped_segment", dropped } }).dump());
        }
    }
    json r;
    r["seq"] = ++seq_;
    r["ts"] = tsMs ? tsMs : nowMs();
    r["source"] = source;
    r["kind"] = kind;
    r["data"] = std::move(payload);
    r["prev"] = prevHash_;
    const std::string line = r.dump();
    prevHash_ = Sha256::hex(line);
    writeLine(line, opt_.immediate.count(kind) > 0);
    return seq_;
}

std::vector<Record> EventLog::query(const Filter &f) const
{
    std::vector<Record> out;
    for (const auto &file : segmentFiles()) {
        std::ifstream in(file);
        std::string line;
        while (std::getline(in, line)) {
            json r;
            try {
                r = json::parse(line);
            } catch (...) {
                continue;
            }
            Record rec { r.value("seq", 0ull), r.value("ts", 0ull), r.value("source", ""), r.value("kind", ""),
                         r.contains("data") ? r["data"].dump() : "null" };
            if (rec.ts < f.from || rec.ts > f.to)
                continue;
            if (!f.source.empty() && rec.source != f.source)
                continue;
            if (!f.kind.empty() && rec.kind != f.kind)
                continue;
            out.push_back(std::move(rec));
        }
    }
    // Pending (not yet flushed) records are not visible; callers flush first.
    if (out.size() > f.limit)
        out.erase(out.begin(), out.end() - static_cast<long>(f.limit));
    return out;
}

VerifyResult EventLog::verify() const
{
    VerifyResult v;
    std::string prev;
    bool first = true;
    for (const auto &file : segmentFiles()) {
        std::ifstream in(file);
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty())
                continue;
            json r;
            try {
                r = json::parse(line);
            } catch (...) {
                v.ok = false;
                v.problem = "unreadable line in " + fs::path(file).filename().string();
                return v;
            }
            const std::string expect = r.value("prev", "");
            // The first record kept may follow a dropped segment: its prev is unknown.
            if (!first && expect != prev) {
                v.ok = false;
                v.firstBadSeq = r.value("seq", 0ull) - 1;
                v.problem = "record " + std::to_string(v.firstBadSeq) + " was changed or removed";
                return v;
            }
            first = false;
            prev = Sha256::hex(line);
        }
    }
    return v;
}

std::size_t EventLog::exportTo(const std::string &path, std::uint64_t from, std::uint64_t to) const
{
    Filter f;
    f.from = from;
    f.to = to;
    f.limit = SIZE_MAX;
    std::ofstream out(path);
    std::size_t n = 0;
    for (const auto &r : query(f)) {
        out << json({ { "seq", r.seq }, { "ts", r.ts }, { "source", r.source }, { "kind", r.kind },
                      { "data", json::parse(r.data) } })
                   .dump()
            << '\n';
        ++n;
    }
    return n;
}

} // namespace esca::eventlog
