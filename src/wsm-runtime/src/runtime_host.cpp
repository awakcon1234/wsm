#include "wsm/child_processes.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/qemu_extra_args.hpp"
#include "wsm/frame_shm.hpp"
#include "wsm/process_identity.hpp"
#include "wsm/vm_health.hpp"
#include "wsm/ssh_port.hpp"

#include <windows.h>
#include <psapi.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace fs = std::filesystem;

namespace wsm::runtime {

const char* rt_state_name(RtState s) {
    switch (s) {
        case RtState::NotInstalled: return "not_installed";
        case RtState::Off: return "stopped";
        case RtState::Starting: return "starting";
        case RtState::Running: return "ready";
        case RtState::Paused: return "paused";
        case RtState::Stopping: return "stopping";
    }
    return "unknown";
}

RuntimeHost::RuntimeHost(std::string root, std::string vm) : root_(std::move(root)), vm_(std::move(vm)) {
    vm_dir_ = root_ + "\\runtime\\reims-ctl\\vms\\" + vm_;
    reims_ctl_ = root_ + "\\cache\\cargo\\bin\\reims-ctl.exe";
}

int RuntimeHost::reims(const std::string& args, std::string* out) const {
    SetEnvironmentVariableA("XDG_DATA_HOME", (root_ + "\\runtime").c_str());
    SetEnvironmentVariableA("XDG_CACHE_HOME", (root_ + "\\cache").c_str());
    SetEnvironmentVariableA("REIMS_CTL_QMP_IN_VM_DIR", "1");   // QMP at <vm>\qmp.sock (terminal.hpp)
    std::string cmd = "\"" + reims_ctl_ + "\" " + args;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    CreatePipe(&rd, &wr, &sa, 0);
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    si.hStdOutput = wr; si.hStdError = wr; si.hStdInput = nul;   // never wait on an input nobody gives
    PROCESS_INFORMATION pi{};
    std::vector<char> buf(cmd.begin(), cmd.end()); buf.push_back(0);
    BOOL started = wsm::runtime::create_owned_process_a(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, root_.c_str(), &si, &pi);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!started) {
        CloseHandle(rd); CloseHandle(wr); return -1;
    }
    CloseHandle(wr);
    std::string acc; char chunk[2048]; DWORD n = 0;
    while (ReadFile(rd, chunk, sizeof(chunk), &n, nullptr) && n) acc.append(chunk, n);
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    std::ofstream(root_ + "\\logs\\runtime.log", std::ios::app) << "reims-ctl " << args << " -> " << code << "\n" << acc << "\n";
    if (out) *out = acc;
    return static_cast<int>(code);
}

uint32_t RuntimeHost::pid() const {
    std::ifstream f(vm_dir_ + "\\qemu.pid");
    uint32_t p = 0;
    if (!(f >> p) || !p) return 0;
    return process_runs_executable(p, root_ + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-system-x86_64.exe") ? p : 0;
}

bool RuntimeHost::qmp(const std::string& json, std::string& resp, uint32_t timeout_ms) const {
    return wsm::core::QmpUnixClient(qmp_socket()).execute(json, resp, timeout_ms);
}

RtStatus RuntimeHost::status() const {
    RtStatus s;
    if (!fs::exists(vm_dir_ + "\\vm.toml")) { s.state = RtState::NotInstalled; return s; }
    s.pid = pid();
    if (!s.pid) { s.state = RtState::Off; return s; }
    std::string r;
    s.qmp_reachable = qmp("{\"execute\":\"query-status\"}", r, 1500);
    if (!s.qmp_reachable) s.state = RtState::Starting;
    else if (r.find("\"running\": true") != std::string::npos || r.find("\"running\":true") != std::string::npos) s.state = RtState::Running;
    else if (r.find("\"paused\"") != std::string::npos) s.state = RtState::Paused;
    else if (r.find("shutdown") != std::string::npos) s.state = RtState::Stopping;
    else s.state = RtState::Starting;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, s.pid);
    if (h) {
        PROCESS_MEMORY_COUNTERS pmc{}; pmc.cb = sizeof(pmc);
        if (GetProcessMemoryInfo(h, &pmc, sizeof(pmc))) s.working_set_mb = pmc.WorkingSetSize >> 20;
        CloseHandle(h);
    }
    return s;
}

bool RuntimeHost::pause(std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    std::string r;
    if (!qmp("{\"execute\":\"stop\"}", r)) { err = "The runtime isn't running."; return false; }
    return true;
}

bool RuntimeHost::resume(std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    std::string r;
    if (!qmp("{\"execute\":\"cont\"}", r)) { err = "The runtime isn't running."; return false; }
    return true;
}

bool RuntimeHost::ensure_running(std::string& err, uint64_t* took_ms) {
    auto t0 = std::chrono::steady_clock::now();
    auto done = [&] {
        if (took_ms) *took_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
        return true;
    };
    auto st = status();
    if (st.state == RtState::NotInstalled) { err = "The macOS runtime isn't installed."; return false; }
    // Setup drives the runtime itself (stops, boots Recovery, restarts): never start it alongside
    // (two QEMUs on one disk) or change its options meanwhile.
    if (std::filesystem::exists(root_ + "\\runtime\\config\\setup-running")) { err = "macOS is still being set up."; return false; }
    if (st.state == RtState::Running || st.state == RtState::Starting) return done();
    if (st.state == RtState::Paused) {
        if (!resume(err)) return false;
        Sleep(250);
        if (status().state != RtState::Paused) return done();
        std::ifstream log_file(vm_dir_ + "\\qemu.log", std::ios::binary | std::ios::ate);
        std::string tail;
        if (log_file) {
            const auto end = log_file.tellg();
            log_file.seekg(end > std::streamoff(8192) ? end - std::streamoff(8192) : std::streampos(0));
            tail.assign(std::istreambuf_iterator<char>(log_file), {});
        }
        if (tail.find("WHPX: Unexpected VP exit code 4") == std::string::npos) {
            err = "The macOS runtime remains paused. Save a diagnostic report in Settings.";
            return false;
        }
        std::lock_guard<std::mutex> l(mu_);
        if (reims("stop " + vm_ + " --force") != 0 || reims("start " + vm_) != 0) {
            err = "The stopped macOS runtime couldn't be restarted."; return false;
        }
        return done();
    }
    std::lock_guard<std::mutex> l(mu_);
    // A PID may now belong to another program. Preserve its file for diagnostics, and
    // never let a stale PID prevent startup or cause an unrelated process to be stopped.
    if (!pid() && fs::exists(vm_dir_ + "\\qemu.pid")) {
        std::string reply;
        if (qmp("{\"execute\":\"query-status\"}", reply, 500)) {
            err = "The runtime process identity couldn't be verified. Save a diagnostic report."; return false;
        }
        std::error_code ec;
        fs::rename(vm_dir_ + "\\qemu.pid", vm_dir_ + "\\qemu.pid.stale-" + std::to_string(GetTickCount64()), ec);
        if (ec) { err = "WSM couldn't preserve the stale runtime process record."; return false; }
    }
    apply_profile();
    ensure_free_ssh_port();
    std::string out;
    if (reims("start " + vm_, &out) != 0) { err = "The macOS runtime didn't start."; return false; }
    return done();
}

void RuntimeHost::resources(int& cpus, uint64_t& memory_mib) const {
    cpus = 4; memory_mib = 5120;
    std::ifstream toml(vm_dir_ + "\\vm.toml");
    for (std::string line; std::getline(toml, line);) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        key.erase(0, key.find_first_not_of(" \t"));
        key.erase(key.find_last_not_of(" \t") + 1);
        const long long v = std::atoll(line.c_str() + eq + 1);
        if (key == "cpus" && v > 0 && v <= 64) cpus = static_cast<int>(v);
        if (key == "memory_mib" && v >= 1024) memory_mib = static_cast<uint64_t>(v);
    }
}

bool RuntimeHost::set_resources(int cpus, uint64_t memory_mib, std::string& err) {
    if (!fs::exists(vm_dir_ + "\\vm.toml")) { err = "The macOS runtime isn't installed."; return false; }
    if (fs::exists(root_ + "\\runtime\\config\\setup-running")) { err = "macOS is still being set up."; return false; }
    std::lock_guard<std::mutex> l(mu_);
    if (reims("set " + vm_ + " --cpus " + std::to_string(cpus) + " --memory " + std::to_string(memory_mib) + "M") != 0) {
        err = "WSM couldn't save the runtime's resources."; return false;
    }
    return true;
}

void RuntimeHost::ensure_free_ssh_port() {
    // Only while the runtime is off: QEMU itself holds the port while it runs.
    if (pid()) return;
    const int current = runtime_ssh_port(root_, vm_);
    if (tcp_port_free(current)) return;
    const int next = pick_free_ssh_port(current);
    if (next <= 0 || next == current) return;
    if (reims("set " + vm_ + " --ssh-port " + std::to_string(next)) == 0)
        std::ofstream(root_ + "\\logs\\runtime.log", std::ios::app)
            << "SSH port " << current << " is used by another program; the runtime now uses " << next << "\n";
}

void RuntimeHost::apply_profile() {
    // v1: frames pushed by QEMU's VNC server (key -> pixel ~46 ms instead of ~580 ms with
    // screendumps), and zero writes stored as nothing (so the image can shrink). Before this was
    // set here it existed only on the machine it was measured on.
    // v2: the installed system disk on virtio-blk instead of emulated SATA (AHCI is slow under
    // WHPX; boot 60 s -> 47 s). Tried once: "2-trial" until macOS is seen up on it
    // (confirm_disk_profile), "2-ahci" when it wasn't and SATA was put back.
    const std::string mark = vm_dir_ + "\\wsm-profile";
    std::string all;
    {
        std::ifstream toml(vm_dir_ + "\\vm.toml");   // closed before reims-ctl rewrites it
        all.assign(std::istreambuf_iterator<char>(toml), std::istreambuf_iterator<char>());
    }
    // Always, once installed: no window for macOS's screen (setup leaves it on; it showed the
    // Apple logo and progress bar at every boot).
    if (std::filesystem::exists(root_ + "\\runtime\\config\\runtime-ready.json") &&
        all.find("REIMS_VGPU_WINDOW = \"0\"") == std::string::npos)
        reims("set " + vm_ + " --env REIMS_VGPU_WINDOW=0");
    // The screen's frames in shared memory for WSM's readers (frame_shm.hpp), in place of QEMU's VNC
    // server; a QEMU without it ignores the variable. --env adds to the VM's variables and touches
    // nothing else: the extra args, a user's among them, stay as they are.
    const std::string frame_shm = wsm::frame_shm::base_name(vm_);
    if (all.find(std::string(wsm::frame_shm::kEnvName) + " = \"" + frame_shm + "\"") == std::string::npos)
        reims("set " + vm_ + " --env " + wsm::frame_shm::kEnvName + "=" + frame_shm);
    // WSM's QEMU options, checked against vm.toml itself (setup replaces the extra args, so a
    // marker file could claim options that are gone): frames pushed by QEMU's VNC server, zero
    // writes stored as nothing (so the image can shrink), and two QMP sockets of WSM's own,
    // held open for input and frame capture (QEMU serves one client per QMP socket).
    // non-adaptive=on: WSM's VNC clients take raw pixels, so QEMU skips the per-area update
    // statistics it keeps for lossy encodings (a walk of the whole screen at every refresh). Not a
    // reason to rewrite the arguments by itself: that would drop arguments a user added.
    std::string d = vm_dir_;
    for (auto& c : d) if (c == '\\') c = '/';
    if (all.find("unix:" + d + "/wsm-cap.sock") == std::string::npos ||
        all.find("l2-cache-size=32M") == std::string::npos) {
        reims("set " + vm_ + " --extra-args \"-vnc 127.0.0.1:15,display=gfx,non-adaptive=on -set drive.disk.detect-zeroes=on -set drive.disk.l2-cache-size=32M"
              " -qmp " + qemu_extra_arg("unix:" + qemu_option_path(d) + "/wsm-in.sock,server=on,wait=off") +
              " -qmp " + qemu_extra_arg("unix:" + qemu_option_path(d) + "/wsm-cap.sock,server=on,wait=off") + "\"");
    }
    std::string v = profile_state();
    if (v.empty() || v == "0") {
        v = "1";
        std::ofstream(mark, std::ios::trunc) << v << "\n";
    }
    // Only once macOS is installed (setup ejects the installer first, as reims-ctl requires).
    if (v == "1" && std::filesystem::exists(root_ + "\\runtime\\config\\runtime-ready.json") &&
        reims("set " + vm_ + " --disk-controller virtio") == 0)
        std::ofstream(mark, std::ios::trunc) << "2-trial\n";
}

std::string RuntimeHost::profile_state() const {
    std::ifstream in(vm_dir_ + "\\wsm-profile");
    std::string v;
    std::getline(in, v);
    while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
    return v;
}

void RuntimeHost::confirm_disk_profile(bool came_up) {
    if (profile_state() != "2-trial") return;
    const std::string mark = vm_dir_ + "\\wsm-profile";
    if (came_up) { std::ofstream(mark, std::ios::trunc) << "2\n"; return; }
    // macOS didn't come up on virtio: back to SATA for good, and start again.
    std::string e;
    {
        std::lock_guard<std::mutex> l(mu_);
        reims("stop " + vm_ + " --force");
        reims("set " + vm_ + " --disk-controller ahci");
        std::ofstream(mark, std::ios::trunc) << "2-ahci\n";
    }
    ensure_running(e);
}

bool RuntimeHost::compact(std::string& err, uint64_t* before_bytes, uint64_t* after_bytes) {
    namespace fs = std::filesystem;
    std::lock_guard<std::mutex> l(mu_);
    if (pid()) { err = "The runtime must be stopped first."; return false; }
    const std::string bin = root_ + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-img.exe";
    const std::string disk = vm_dir_ + "\\disk.qcow2", tmp = vm_dir_ + "\\disk.compact.qcow2", old = vm_dir_ + "\\disk.old.qcow2";
    std::error_code ec;
    // Follow a link: the runtime's folder may live on another drive.
    uint64_t before = fs::file_size(disk, ec);
    if (ec) { err = "The runtime's disk wasn't found."; return false; }
    // Enough room for the new file next to the old one (it ends up far smaller than this).
    auto space = fs::space(vm_dir_, ec);
    if (!ec && space.available < before / 2) { err = "Not enough free space to compact the runtime."; return false; }
    fs::remove(tmp, ec);
    auto run = [](const std::string& cmdline, DWORD timeout_ms) {
        STARTUPINFOA si{}; si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        std::string cl = cmdline;
        if (!wsm::runtime::create_owned_process_a(nullptr, cl.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                            nullptr, nullptr, &si, &pi)) return -1;
        DWORD w = WaitForSingleObject(pi.hProcess, timeout_ms);
        if (w != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        return static_cast<int>(code);
    };
    // Flattens any backing chain, skips unused and zero clusters, compresses the rest (zstd).
    int rc = run("\"" + bin + "\" convert -c -m 8 -W -O qcow2 -o compression_type=zstd \"" + disk + "\" \"" + tmp + "\"",
                 3 * 60 * 60 * 1000);
    if (rc != 0 || run("\"" + bin + "\" check -q \"" + tmp + "\"", 30 * 60 * 1000) != 0) {
        fs::remove(tmp, ec);
        err = "The runtime's disk couldn't be compacted.";
        return false;
    }
    fs::remove(old, ec);
    fs::rename(disk, old, ec);
    if (ec) { fs::remove(tmp, ec); err = "The runtime's disk is in use."; return false; }
    fs::rename(tmp, disk, ec);
    if (ec) { std::error_code e2; fs::rename(old, disk, e2); err = "The compacted disk couldn't be put in place."; return false; }
    fs::remove(old, ec);
    if (before_bytes) *before_bytes = before;
    if (after_bytes) *after_bytes = fs::file_size(disk, ec);
    return true;
}

bool RuntimeHost::shutdown(std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    if (!pid()) return true;
    std::string r;
    qmp("{\"execute\":\"cont\"}", r);  // a paused guest can't hear the power button
    if (reims("stop " + vm_) != 0) { err = "The runtime didn't shut down cleanly."; return false; }
    return true;
}

} // namespace wsm::runtime
