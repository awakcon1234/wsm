#pragma once
// Updates for WSM itself.
//
// Once a day (and when Settings asks) the newest release of the GitHub repository WSM_UPDATE_REPO (CMake) is read.
// Installing an update:
//   - WSM installed with winget: `winget upgrade --id awakcon1234.WSM` (winget verifies the
//     installer against its manifest);
//   - otherwise the release's WSM-Setup-<version>.exe is downloaded, its size and (when GitHub
//     publishes one) SHA-256 digest are checked, and it runs silently as an upgrade of this
//     installation (/VERYSILENT /UPGRADE=1).
// Either way the installer replaces WSM's program files only; the macOS runtime, apps and
// settings stay. The runtime has to be stopped first (the installer refuses otherwise), and
// WSM Manager is opened again afterwards.
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace wsm::runtime {

// -1, 0 or 1 like strcmp, for dotted versions such as "0.2.4" or "v0.10.1" (non-digits ignored).
int compare_versions(const std::string& a, const std::string& b);

struct UpdateState {
    std::string current;
    std::string latest;          // newest release version, without a leading "v"
    std::string installer_url;   // its WSM-Setup-*.exe
    uint64_t installer_size = 0;
    std::string installer_sha256;  // lowercase hex, empty when GitHub has none
    bool available = false;
    bool checking = false;
    bool installing = false;
    bool automatic = false;      // install by itself when an update is found and macOS is stopped
    bool winget = false;         // this installation is managed by winget
    std::string error;
    int64_t checked_at = 0;      // seconds since 1970, 0 = never
};

class Updater {
public:
    explicit Updater(std::string wsm_root);
    ~Updater();

    UpdateState state() const;
    std::string state_json() const;
    void check_async();                       // no-op while a check runs
    void set_automatic(bool on);
    // Starts the update in a process of its own (it outlives wsmd, which the installer closes).
    // The runtime must already be stopped.
    bool install(std::string& error);
    // Called periodically by wsmd: checks once a day; with automatic updates on, installs when
    // `runtime_stopped`.
    void tick(bool runtime_stopped);

private:
    void check_now();
    bool detect_winget() const;

    std::string root_;
    mutable std::mutex mu_;
    UpdateState st_;
    std::thread worker_;
    std::atomic<bool> busy_{false};
};

} // namespace wsm::runtime
