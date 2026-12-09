#pragma once
// Read-only runtime metrics for the manager's Monitor view (GET /api/vm/metrics).
//
// Host numbers come from the QEMU process (CPU time, memory, I/O, start time); guest numbers
// from one cheap command over WindowStreamer's persistent shell. Sampling happens on a
// background thread and only while somebody is asking: json() never blocks on the runtime, and
// a stopped or paused runtime is never started, resumed or kept awake to collect metrics.
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace wsm::runtime {

class RuntimeHost;
class WindowStreamer;

struct GuestMetrics {
    double load1 = 0, load5 = 0, load15 = 0;
    int ncpu = 0;
    double cpu_percent = 0;          // 0..100 across all guest cores
    uint64_t mem_total_mb = 0;
    uint64_t mem_used_mb = 0;        // app + wired + compressed, as Activity Monitor counts it
    uint64_t mem_app_mb = 0;
    uint64_t mem_wired_mb = 0;
    uint64_t mem_compressed_mb = 0;
    uint64_t mem_cached_mb = 0;      // file-backed + purgeable: given back on demand
    uint64_t mem_free_mb = 0;
    uint64_t swap_used_mb = 0;
    uint64_t swap_total_mb = 0;
    int pressure_level = 0;          // kern.memorystatus_vm_pressure_level: 1 normal, 2 warn, 4 critical
    uint64_t disk_total_mb = 0;
    uint64_t disk_free_mb = 0;
    uint64_t uptime_s = 0;
};

// The command whose output parse_guest_metrics() reads.
const char* guest_metrics_command();
// False when the text carries no usable memory or CPU figures.
bool parse_guest_metrics(const std::string& text, GuestMetrics& out);

class VmMetrics {
public:
    VmMetrics(const RuntimeHost& runtime, WindowStreamer& streamer);
    ~VmMetrics();
    VmMetrics(const VmMetrics&) = delete;
    VmMetrics& operator=(const VmMetrics&) = delete;

    // The latest sample as JSON. Returns at once; the first call starts the sampler.
    // vcpus / ram_mb: what the runtime is configured with (vm.toml).
    std::string json(int vcpus, int ram_mb);

private:
    void run();
    void sample_host();
    void sample_guest();

    const RuntimeHost& runtime_;
    WindowStreamer& streamer_;

    std::mutex mu_;
    std::condition_variable cv_;
    std::thread worker_;
    bool stop_ = false;
    int64_t last_request_ms_ = 0;

    // Latest sample (guarded by mu_).
    struct Host {
        bool valid = false;
        int64_t at_ms = 0;
        std::string state = "unknown";
        uint32_t pid = 0;
        bool qmp = false;
        uint64_t uptime_s = 0;
        double cores_used = -1;      // -1: no rate yet (needs two samples)
        uint64_t working_set_mb = 0, private_mb = 0;
        double io_read_bps = -1, io_write_bps = -1;
        int host_cpus = 0;
        uint64_t host_mem_total_mb = 0, host_mem_avail_mb = 0;
        uint64_t disk_image_mb = 0, disk_host_free_mb = 0;
        std::string disk_drive;
    } host_;
    bool guest_valid_ = false;
    int64_t guest_at_ms_ = 0;
    std::string guest_reason_ = "not_sampled";
    GuestMetrics guest_;

    // Sampler-thread state.
    uint32_t prev_pid_ = 0;
    uint64_t prev_cpu_100ns_ = 0, prev_io_read_ = 0, prev_io_write_ = 0;
    int64_t prev_at_ms_ = 0;
    int64_t disk_at_ms_ = 0;
    int64_t guest_retry_at_ms_ = 0;
};

}  // namespace wsm::runtime
