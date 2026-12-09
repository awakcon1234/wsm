#include "wsm/vm_metrics.hpp"
#include "wsm/compositor.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/window_streamer.hpp"
#include <windows.h>
#include <filesystem>
#include <iostream>

// Output of guest_metrics_command() captured from a macOS Tahoe runtime.
static const char* kSample =
    "vm.loadavg: { 1.28 2.06 1.82 }\n"
    "hw.ncpu: 8\n"
    "hw.memsize: 17179869184\n"
    "hw.pagesize: 4096\n"
    "kern.memorystatus_vm_pressure_level: 2\n"
    "vm.swapusage: total = 2048.00M  used = 512.50M  free = 1535.50M  (encrypted)\n"
    "kern.boottime: { sec = 1796791687, usec = 63480 } Tue Dec  8 20:48:07 2026\n"
    "now: 1796795287\n"
    "Mach Virtual Memory Statistics: (page size of 4096 bytes)\n"
    "Pages free:                                  3015569.\n"
    "Pages active:                                 270038.\n"
    "Pages inactive:                               415383.\n"
    "Pages speculative:                            150310.\n"
    "Pages throttled:                                   0.\n"
    "Pages wired down:                             342060.\n"
    "Pages purgeable:                               12947.\n"
    "\"Translation faults\":                        5652173.\n"
    "File-backed pages:                            341134.\n"
    "Anonymous pages:                              494597.\n"
    "Pages stored in compressor:                    90000.\n"
    "Pages occupied by compressor:                  25600.\n"
    "disk: 134012888 109442684\n"
    "cpusum: 61.7\n";

#define CHECK(cond) do { if (!(cond)) { std::cerr << "failed: " #cond " (line " << __LINE__ << ")\n"; return 1; } } while (0)

int main() {
    wsm::runtime::GuestMetrics g;
    CHECK(wsm::runtime::parse_guest_metrics(kSample, g));
    CHECK(g.ncpu == 8);
    CHECK(g.load1 > 1.27 && g.load1 < 1.29 && g.load15 > 1.81 && g.load15 < 1.83);
    CHECK(g.cpu_percent > 7.7 && g.cpu_percent < 7.8);          // 61.7 over 8 cores
    CHECK(g.mem_total_mb == 16384);
    CHECK(g.mem_wired_mb == 342060ull * 4096 >> 20);
    CHECK(g.mem_compressed_mb == 100);
    CHECK(g.mem_app_mb == (494597ull * 4096 >> 20) - (12947ull * 4096 >> 20));
    CHECK(g.mem_used_mb == g.mem_app_mb + g.mem_wired_mb + g.mem_compressed_mb);
    CHECK(g.pressure_level == 2);
    CHECK(g.swap_total_mb == 2048 && g.swap_used_mb == 513);
    CHECK(g.uptime_s == 3600);
    CHECK(g.disk_total_mb == 134012888ull >> 10 && g.disk_free_mb == 109442684ull >> 10);

    // CRLF line ends (the Windows ssh client can add them) read the same.
    std::string crlf;
    for (const char* p = kSample; *p; ++p) { if (*p == '\n') crlf += '\r'; crlf += *p; }
    wsm::runtime::GuestMetrics c;
    CHECK(wsm::runtime::parse_guest_metrics(crlf, c));
    CHECK(c.mem_used_mb == g.mem_used_mb && c.ncpu == 8 && c.uptime_s == 3600);

    // Nothing usable: an error message, or an empty answer.
    CHECK(!wsm::runtime::parse_guest_metrics("zsh: command not found: sysctl\n", c));
    CHECK(!wsm::runtime::parse_guest_metrics("", c));

    // The sampler against a root with no runtime: answers at once, reports the runtime as
    // off, and never asks the (absent) guest.
    {
        namespace fs = std::filesystem;
        const auto root = fs::temp_directory_path() / ("wsm-metrics-test-" + std::to_string(GetCurrentProcessId()));
        fs::create_directories(root);
        std::string json;
        {
            wsm::compositor::RootlessCompositor compositor;
            wsm::runtime::RuntimeHost runtime(root.string());
            wsm::runtime::WindowStreamer streamer(compositor, root.string());
            wsm::runtime::VmMetrics metrics(runtime, streamer);
            json = metrics.json(4, 8192);
            CHECK(json.find("\"ok\":true") != std::string::npos);
            for (int i = 0; i < 100 && json.find("\"sampled\":true") == std::string::npos; ++i) {
                Sleep(100);
                json = metrics.json(4, 8192);
            }
        }
        std::error_code ec;
        fs::remove_all(root, ec);
        CHECK(json.find("\"sampled\":true") != std::string::npos);
        CHECK(json.find("\"pid\":0") != std::string::npos);
        CHECK(json.find("\"vcpus\":4,\"ram_mb\":8192") != std::string::npos);
        CHECK(json.find("\"cpu_percent\":null") != std::string::npos);
        CHECK(json.find("\"guest\":{\"available\":false,\"reason\":\"stopped\"}") != std::string::npos);
    }
    std::cout << "vm metrics tests passed\n";
    return 0;
}
