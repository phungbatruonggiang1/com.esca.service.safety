// The Event Log (SDD-73): append-only JSON lines in segments, each record
// chained to the previous one by SHA-256, so an edited line is evident.
//
//   {"seq":1042,"ts":1795400000123,"source":"guard","kind":"level","data":{...},"prev":"9f2c…"}
//
// `prev` is the SHA-256 of the previous record's line (without the newline).
// Critical kinds are written and synced at once; others are buffered and
// synced by flush().

#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace esca::eventlog {

struct Record {
    std::uint64_t seq = 0;
    std::uint64_t ts = 0;
    std::string source, kind, data; ///< data is JSON text
};

struct Filter {
    std::uint64_t from = 0, to = UINT64_MAX;
    std::string source, kind;
    std::size_t limit = 1000;
};

struct VerifyResult {
    bool ok = true;
    std::uint64_t firstBadSeq = 0;
    std::string problem;
};

class EventLog {
public:
    struct Options {
        std::string dir;
        std::size_t segmentBytes = 4 * 1024 * 1024;
        std::size_t segments = 16;
        std::set<std::string> immediate { "level", "deny", "fault", "panic" };
    };

    explicit EventLog(Options options);
    ~EventLog();

    /// Appends one record; `data` must be a JSON value. Returns its seq.
    std::uint64_t append(const std::string &source, const std::string &kind, const std::string &data,
                         std::uint64_t tsMs = 0);
    void flush();

    std::vector<Record> query(const Filter &f) const;
    VerifyResult verify() const;

    /// Writes records in [from, to] to `path` as JSON lines; returns the count.
    std::size_t exportTo(const std::string &path, std::uint64_t from, std::uint64_t to) const;

    std::uint64_t lastSeq() const { return seq_; }

private:
    std::vector<std::string> segmentFiles() const;
    void openSegment(bool fresh);
    void writeLine(const std::string &line, bool sync);

    Options opt_;
    int fd_ = -1;
    std::string current_;
    std::size_t currentSize_ = 0;
    std::uint64_t seq_ = 0;
    std::string prevHash_;
    std::string pending_;
};

} // namespace esca::eventlog
