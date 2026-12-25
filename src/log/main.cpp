// esca-logd: the board's Event Log (SDD-73). D-Bus: vn.sparc.esca.Log1.

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <nlohmann/json.hpp>

#include <esca/core/core.hpp>

#include "event_log.hpp"

using namespace esca;
using namespace esca::eventlog;
namespace fs = std::filesystem;

namespace {

/// Kernel crash records left in pstore by the previous boot become `panic`
/// records, then are removed so they are counted once.
void collectPstore(EventLog &log, const std::string &dir, bool remove)
{
    std::error_code ec;
    for (const auto &e : fs::directory_iterator(dir, ec)) {
        std::ifstream in(e.path());
        std::ostringstream s;
        s << in.rdbuf();
        std::string text = s.str();
        if (text.size() > 8192)
            text = text.substr(text.size() - 8192); // the end of dmesg holds the panic
        log.append("kernel", "panic", nlohmann::json({ { "file", e.path().filename().string() }, { "tail", text } }).dump());
        if (remove)
            fs::remove(e.path(), ec);
    }
}

} // namespace

int main(int argc, char **argv)
try {
    Service svc({ "log", "vn.sparc.esca.Log1" }, argc, argv);
    const auto &cfg = svc.config();
    EventLog::Options opt;
    opt.dir = cfg.get("store.dir", "/var/lib/esca/log");
    opt.segmentBytes = static_cast<std::size_t>(cfg.getInt("store.segment_mb", 4)) * 1024 * 1024;
    opt.segments = static_cast<std::size_t>(cfg.getInt("store.segments", 16));
    if (auto kinds = cfg.getList("sync.immediate"); !kinds.empty())
        opt.immediate = { kinds.begin(), kinds.end() };
    EventLog log(opt);

    if (cfg.getBool("collect.pstore", true))
        collectPstore(log, cfg.get("collect.pstore_dir", "/sys/fs/pstore"), cfg.getBool("collect.pstore_remove", true));
    log.append("logd", "info", nlohmann::json({ { "event", "start" } }).dump());

    auto object = sdbus::createObject(svc.bus(), svc.objectPath());
    const auto iface = svc.interfaceName();
    object->addVTable(
        sdbus::registerMethod("Append")
            .implementedAs([&](const std::string &source, const std::string &kind, const std::string &data) {
                if (source.empty() || kind.empty())
                    error::raise(error::InvalidArgument, "source and kind are required");
                std::uint64_t seq = 0;
                try {
                    seq = log.append(source, kind, data.empty() ? "null" : data);
                } catch (const nlohmann::json::exception &) {
                    error::raise(error::InvalidArgument, "data is not JSON");
                }
                object->emitSignal("Appended").onInterface(iface).withArguments(seq, source, kind);
            }),
        sdbus::registerMethod("Query").implementedAs([&](const std::map<std::string, sdbus::Variant> &filter) {
            log.flush();
            Filter f;
            for (const auto &[k, v] : filter) {
                if (k == "from") f.from = v.get<uint64_t>();
                else if (k == "to") f.to = v.get<uint64_t>();
                else if (k == "source") f.source = v.get<std::string>();
                else if (k == "kind") f.kind = v.get<std::string>();
                else if (k == "limit") f.limit = v.get<uint32_t>();
            }
            std::vector<sdbus::Struct<uint64_t, uint64_t, std::string, std::string, std::string>> out;
            for (const auto &r : log.query(f))
                out.emplace_back(r.seq, r.ts, r.source, r.kind, r.data);
            return out;
        }),
        sdbus::registerMethod("Export").implementedAs([&](uint64_t from, uint64_t to, const std::string &target) {
            log.flush();
            std::string dir = target;
            if (target == "usb")
                dir = cfg.get("export.usb_dir", "/media/usb");
            else if (target == "cloud")
                error::raise(error::Unavailable, "export to the cloud goes through esca-cloud-client (not available yet)");
            if (!fs::is_directory(dir))
                error::raise(error::NotFound, "no directory " + dir);
            const auto now = std::chrono::system_clock::now().time_since_epoch();
            const std::string path = (fs::path(dir) / ("esca-events-" +
                std::to_string(std::chrono::duration_cast<std::chrono::seconds>(now).count()) + ".jsonl")).string();
            log.exportTo(path, from, to);
            return path;
        }),
        sdbus::registerMethod("Verify").implementedAs([&] {
            log.flush();
            const auto v = log.verify();
            return std::make_tuple(v.ok, v.firstBadSeq);
        }),
        sdbus::registerMethod("Flush").implementedAs([&] { log.flush(); }),
        sdbus::registerSignal("Appended").withParameters<uint64_t, std::string, std::string>())
        .forInterface(iface);

    svc.every(std::chrono::seconds(cfg.getInt("sync.interval_s", 5)), [&] { log.flush(); });
    const int r = svc.run();
    log.append("logd", "info", nlohmann::json({ { "event", "stop" } }).dump());
    log.flush();
    return r;
} catch (const std::exception &e) {
    std::fprintf(stderr, "esca-logd: fatal: %s\n", e.what());
    return 1;
}
