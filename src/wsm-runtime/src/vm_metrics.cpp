#include "wsm/vm_metrics.hpp"

#include "wsm/runtime_host.hpp"
#include "wsm/window_streamer.hpp"

#include <windows.h>
#include <psapi.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <sstream>

namespace wsm::runtime {

namespace {

constexpr int64_t kHostIntervalMs = 2000;    // host figures: cheap, local
constexpr int64_t kGuestIntervalMs = 4000;   // guest figures: one short command over SSH
constexpr int64_t kDiskIntervalMs = 30000;   // image size / free space barely move
constexpr int64_t kDemandWindowMs = 15000;   // stop sampling this long after the last request
constexpr int64_t kGuestBackoffMs = 15000;   // after a failed guest command

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

uint64_t ft64(const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

std::string num(double v, int digits = 1) {
    char b[48];
    std::snprintf(b, sizeof(b), "%.*f", digits, v);
    return b;
}

std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o.push_back('\\'); o.push_back(c); }
        else if (static_cast<unsigned char>(c) < 0x20) o.push_back(' ');
        else o.push_back(c);
    }
    return o;
}

// The value after "<key>:" on the line that starts with it ("" when the line is missing).
std::string field(const std::string& text, const std::string& key) {
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        if (text.compare(pos, key.size(), key) == 0 && pos + key.size() < eol && text[pos + key.size()] == ':') {
            std::string v = text.substr(pos + key.size() + 1, eol - pos - key.size() - 1);
            while (!v.empty() && (v.back() == '\r' || v.back() == ' ' || v.back() == '.')) v.pop_back();
            size_t b = v.find_first_not_of(" \t");
            return b == std::string::npos ? "" : v.substr(b);
        }
        pos = eol + 1;
    }
    return "";
}

uint64_t u64(const std::string& s) { return s.empty() ? 0 : std::strtoull(s.c_str(), nullptr, 10); }

// "total = 1024.00M  used = 12.50M  free = ..." -> MB for one of the labels.
uint64_t swap_mb(const std::string& s, const char* label) {
    size_t p = s.find(label);
    if (p == std::string::npos) return 0;
    p = s.find('=', p);
    if (p == std::string::npos) return 0;
    char* end = nullptr;
    double v = std::strtod(s.c_str() + p + 1, &end);
    if (end && *end == 'G') v *= 1024;
    else if (end && *end == 'K') v /= 1024;
    return static_cast<uint64_t>(v + 0.5);
}

}  // namespace

const char* guest_metrics_command() {
    // One sysctl, vm_stat, df and ps: about 70 ms in the runtime, no sampling delay (top -l
    // would take a second). Every line is "<name>: <value>", which is what field() reads.
    return "sysctl vm.loadavg hw.ncpu hw.memsize hw.pagesize kern.memorystatus_vm_pressure_level vm.swapusage kern.boottime; "
           "echo \"now: $(date +%s)\"; vm_stat; "
           "df -k /System/Volumes/Data | awk 'END {print \"disk: \" $2 \" \" $4}'; "
           "ps -A -o %cpu= | awk '{s+=$1} END {print \"cpusum: \" s}'";
}

bool parse_guest_metrics(const std::string& text, GuestMetrics& g) {
    g = GuestMetrics{};
    const std::string load = field(text, "vm.loadavg");          // "{ 1.28 2.06 1.82 }"
    if (!load.empty()) std::sscanf(load.c_str(), "{ %lf %lf %lf", &g.load1, &g.load5, &g.load15);
    g.ncpu = static_cast<int>(u64(field(text, "hw.ncpu")));
    const uint64_t memsize = u64(field(text, "hw.memsize"));
    uint64_t page = u64(field(text, "hw.pagesize"));
    if (!page) page = 4096;
    g.pressure_level = static_cast<int>(u64(field(text, "kern.memorystatus_vm_pressure_level")));
    const std::string swap = field(text, "vm.swapusage");
    g.swap_total_mb = swap_mb(swap, "total");
    g.swap_used_mb = swap_mb(swap, "used");

    const std::string boot = field(text, "kern.boottime");       // "{ sec = 1796791687, usec = 63480 } ..."
    const uint64_t now = u64(field(text, "now"));
    if (size_t p = boot.find("sec = "); p != std::string::npos) {
        const uint64_t sec = std::strtoull(boot.c_str() + p + 6, nullptr, 10);
        if (sec && now > sec) g.uptime_s = now - sec;
    }

    auto pages_mb = [&](const char* key) { return u64(field(text, key)) * page >> 20; };
    const uint64_t anon = pages_mb("Anonymous pages"), purgeable = pages_mb("Pages purgeable");
    g.mem_total_mb = memsize >> 20;
    g.mem_wired_mb = pages_mb("Pages wired down");
    g.mem_compressed_mb = pages_mb("Pages occupied by compressor");
    g.mem_app_mb = anon > purgeable ? anon - purgeable : 0;
    g.mem_cached_mb = pages_mb("File-backed pages") + purgeable;
    g.mem_free_mb = pages_mb("Pages free") + pages_mb("Pages speculative");
    g.mem_used_mb = g.mem_app_mb + g.mem_wired_mb + g.mem_compressed_mb;
    if (g.mem_total_mb && g.mem_used_mb > g.mem_total_mb) g.mem_used_mb = g.mem_total_mb;

    const std::string disk = field(text, "disk");                // "<total KiB> <available KiB>"
    if (!disk.empty()) {
        unsigned long long total = 0, avail = 0;
        if (std::sscanf(disk.c_str(), "%llu %llu", &total, &avail) == 2) {
            g.disk_total_mb = total >> 10;
            g.disk_free_mb = avail >> 10;
        }
    }

    const std::string cpusum = field(text, "cpusum");            // sum of per-process %cpu (100 = one core)
    const bool has_cpu = !cpusum.empty() && g.ncpu > 0;
    if (has_cpu) {
        g.cpu_percent = std::strtod(cpusum.c_str(), nullptr) / g.ncpu;
        if (g.cpu_percent < 0) g.cpu_percent = 0;
        if (g.cpu_percent > 100) g.cpu_percent = 100;
    }
    return g.mem_total_mb > 0 || has_cpu;
}

VmMetrics::VmMetrics(const RuntimeHost& runtime, WindowStreamer& streamer)
    : runtime_(runtime), streamer_(streamer) {}

VmMetrics::~VmMetrics() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void VmMetrics::run() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait_for(lock, std::chrono::milliseconds(500));
            if (stop_) return;
            if (now_ms() - last_request_ms_ > kDemandWindowMs) {
                // Nobody is looking: forget the rates so a later sample doesn't average over the gap.
                prev_pid_ = 0;
                continue;
            }
            if (host_.valid && now_ms() - host_.at_ms < kHostIntervalMs) continue;
        }
        sample_host();
        sample_guest();
    }
}

void VmMetrics::sample_host() {
    Host h;
    const RtStatus st = runtime_.status();
    h.state = rt_state_name(st.state);
    h.pid = st.pid;
    h.qmp = st.qmp_reachable;
    h.working_set_mb = st.working_set_mb;
    const int64_t now = now_ms();
    h.at_ms = now;

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    h.host_cpus = static_cast<int>(si.dwNumberOfProcessors);
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        h.host_mem_total_mb = ms.ullTotalPhys >> 20;
        h.host_mem_avail_mb = ms.ullAvailPhys >> 20;
    }

    if (h.pid) {
        if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, h.pid)) {
            FILETIME created{}, exited{}, kernel{}, user{};
            if (GetProcessTimes(p, &created, &exited, &kernel, &user)) {
                FILETIME nowft{};
                GetSystemTimeAsFileTime(&nowft);
                if (ft64(nowft) > ft64(created)) h.uptime_s = (ft64(nowft) - ft64(created)) / 10000000ULL;
                const uint64_t cpu = ft64(kernel) + ft64(user);
                IO_COUNTERS io{};
                const bool has_io = GetProcessIoCounters(p, &io) != 0;
                if (prev_pid_ == h.pid && now > prev_at_ms_ && cpu >= prev_cpu_100ns_) {
                    const double secs = (now - prev_at_ms_) / 1000.0;
                    h.cores_used = (cpu - prev_cpu_100ns_) / 1e7 / secs;
                    if (has_io && io.ReadTransferCount >= prev_io_read_ && io.WriteTransferCount >= prev_io_write_) {
                        h.io_read_bps = (io.ReadTransferCount - prev_io_read_) / secs;
                        h.io_write_bps = (io.WriteTransferCount - prev_io_write_) / secs;
                    }
                }
                prev_pid_ = h.pid;
                prev_cpu_100ns_ = cpu;
                prev_io_read_ = has_io ? io.ReadTransferCount : 0;
                prev_io_write_ = has_io ? io.WriteTransferCount : 0;
                prev_at_ms_ = now;
            }
            PROCESS_MEMORY_COUNTERS_EX pmc{};
            pmc.cb = sizeof(pmc);
            if (GetProcessMemoryInfo(p, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
                h.working_set_mb = pmc.WorkingSetSize >> 20;
                h.private_mb = pmc.PrivateUsage >> 20;
            }
            CloseHandle(p);
        }
    } else {
        prev_pid_ = 0;
    }

    // The runtime's disk image on the host (it may live on another drive through a link).
    bool disk_due;
    {
        std::lock_guard<std::mutex> lock(mu_);
        disk_due = !host_.valid || now - disk_at_ms_ >= kDiskIntervalMs;
        if (!disk_due) {
            h.disk_image_mb = host_.disk_image_mb;
            h.disk_host_free_mb = host_.disk_host_free_mb;
            h.disk_drive = host_.disk_drive;
        }
    }
    if (disk_due) {
        std::error_code ec;
        const std::filesystem::path image = std::filesystem::path(runtime_.vm_dir()) / "disk.qcow2";
        std::filesystem::path real = std::filesystem::canonical(image, ec);
        if (!ec) {
            const auto size = std::filesystem::file_size(real, ec);
            if (!ec) h.disk_image_mb = static_cast<uint64_t>(size) >> 20;
            const auto space = std::filesystem::space(real.parent_path(), ec);
            if (!ec) h.disk_host_free_mb = static_cast<uint64_t>(space.available) >> 20;
            h.disk_drive = real.root_name().string();
        }
        disk_at_ms_ = now;
    }

    h.valid = true;
    std::lock_guard<std::mutex> lock(mu_);
    host_ = std::move(h);
}

void VmMetrics::sample_guest() {
    std::string state;
    int64_t last_guest;
    {
        std::lock_guard<std::mutex> lock(mu_);
        state = host_.state;
        last_guest = guest_at_ms_;
    }
    // Only a running, connected runtime is asked. A paused one would not answer (and must not
    // be resumed for this); a stopped one has nothing to say.
    const char* reason = nullptr;
    if (state != "ready") reason = state == "paused" ? "paused" : state == "stopped" || state == "not_installed" ? "stopped" : "starting";
    else if (!streamer_.watching()) reason = "not_connected";
    if (reason) {
        std::lock_guard<std::mutex> lock(mu_);
        guest_valid_ = false;
        guest_reason_ = reason;
        return;
    }
    const int64_t now = now_ms();
    if (now < guest_retry_at_ms_) return;
    if (last_guest && now - last_guest < kGuestIntervalMs) {
        std::lock_guard<std::mutex> lock(mu_);
        if (guest_valid_) return;
    }

    std::string out;
    GuestMetrics g;
    // counts_as_activity = false: watching the monitor must not keep the runtime from idling.
    const int rc = streamer_.quick(guest_metrics_command(), &out, 4000, false);
    const bool ok = rc == 0 && parse_guest_metrics(out, g);
    std::lock_guard<std::mutex> lock(mu_);
    guest_at_ms_ = now_ms();
    if (ok) {
        guest_ = g;
        guest_valid_ = true;
        guest_reason_.clear();
    } else {
        guest_valid_ = false;
        guest_reason_ = "no_answer";
        guest_retry_at_ms_ = guest_at_ms_ + kGuestBackoffMs;
    }
}

std::string VmMetrics::json(int vcpus, int ram_mb) {
    std::unique_lock<std::mutex> lock(mu_);
    last_request_ms_ = now_ms();
    if (!worker_.joinable() && !stop_) worker_ = std::thread([this] { run(); });
    cv_.notify_all();

    const int64_t now = now_ms();
    std::ostringstream o;
    o << "{\"ok\":true,\"sampled\":" << (host_.valid ? "true" : "false")
      << ",\"interval_ms\":" << kHostIntervalMs
      << ",\"state\":\"" << esc(host_.state) << "\""
      << ",\"host\":";
    if (!host_.valid) o << "null";
    else {
        const Host& h = host_;
        o << "{\"age_ms\":" << (now - h.at_ms)
          << ",\"pid\":" << h.pid
          << ",\"qmp_reachable\":" << (h.qmp ? "true" : "false")
          << ",\"uptime_s\":" << h.uptime_s
          << ",\"vcpus\":" << vcpus << ",\"ram_mb\":" << ram_mb
          << ",\"cpu_cores_used\":";
        if (h.cores_used < 0) o << "null"; else o << num(h.cores_used, 2);
        o << ",\"cpu_percent\":";            // share of the runtime's own vCPUs
        if (h.cores_used < 0 || vcpus <= 0) o << "null";
        else { double p = h.cores_used / vcpus * 100.0; o << num(p > 100 ? 100 : p); }
        o << ",\"cpu_host_percent\":";       // share of the whole PC
        if (h.cores_used < 0 || h.host_cpus <= 0) o << "null";
        else { double p = h.cores_used / h.host_cpus * 100.0; o << num(p > 100 ? 100 : p); }
        o << ",\"working_set_mb\":" << h.working_set_mb
          << ",\"private_mb\":" << h.private_mb
          << ",\"io_read_bps\":";
        if (h.io_read_bps < 0) o << "null"; else o << num(h.io_read_bps, 0);
        o << ",\"io_write_bps\":";
        if (h.io_write_bps < 0) o << "null"; else o << num(h.io_write_bps, 0);
        o << ",\"host_cpus\":" << h.host_cpus
          << ",\"host_mem_total_mb\":" << h.host_mem_total_mb
          << ",\"host_mem_avail_mb\":" << h.host_mem_avail_mb
          << ",\"disk_image_mb\":" << h.disk_image_mb
          << ",\"disk_host_free_mb\":" << h.disk_host_free_mb
          << ",\"disk_drive\":\"" << esc(h.disk_drive) << "\"}";
    }
    o << ",\"guest\":";
    if (!guest_valid_) o << "{\"available\":false,\"reason\":\"" << esc(guest_reason_) << "\"}";
    else {
        const GuestMetrics& g = guest_;
        const char* pressure = g.pressure_level >= 4 ? "critical" : g.pressure_level >= 2 ? "warn"
                             : g.pressure_level == 1 ? "normal" : "unknown";
        o << "{\"available\":true,\"age_ms\":" << (now - guest_at_ms_)
          << ",\"uptime_s\":" << g.uptime_s
          << ",\"ncpu\":" << g.ncpu
          << ",\"cpu_percent\":" << num(g.cpu_percent)
          << ",\"load1\":" << num(g.load1, 2) << ",\"load5\":" << num(g.load5, 2) << ",\"load15\":" << num(g.load15, 2)
          << ",\"mem_total_mb\":" << g.mem_total_mb
          << ",\"mem_used_mb\":" << g.mem_used_mb
          << ",\"mem_app_mb\":" << g.mem_app_mb
          << ",\"mem_wired_mb\":" << g.mem_wired_mb
          << ",\"mem_compressed_mb\":" << g.mem_compressed_mb
          << ",\"mem_cached_mb\":" << g.mem_cached_mb
          << ",\"mem_free_mb\":" << g.mem_free_mb
          << ",\"mem_pressure\":\"" << pressure << "\""
          << ",\"swap_used_mb\":" << g.swap_used_mb
          << ",\"swap_total_mb\":" << g.swap_total_mb
          << ",\"disk_total_mb\":" << g.disk_total_mb
          << ",\"disk_free_mb\":" << g.disk_free_mb
          << ",\"disk_used_mb\":" << (g.disk_total_mb > g.disk_free_mb ? g.disk_total_mb - g.disk_free_mb : 0)
          << "}";
    }
    o << "}";
    return o.str();
}

}  // namespace wsm::runtime
