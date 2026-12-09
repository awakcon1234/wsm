#include "wsm/host_probe.hpp"
#include "wsm/vm_manager.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/compositor.hpp"
#include "wsm/services.hpp"
#include "wsm/app_registry.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/paths.hpp"
#include "wsm/daemon_client.hpp"
#include "wsm/mcp_server.hpp"
#include "wsm/ssh_port.hpp"
#include "wsm/ssh_private_key.hpp"
#include "wsm/ssh_tools.hpp"
#include "wsm/reims_registry.hpp"
#include "wsm/terminal.hpp"
#include "wsm/version.hpp"
#include "wsm/remote_server.hpp"

#include <windows.h>
#include <tlhelp32.h>
#include <shlobj.h>
#include <shellapi.h>
#include <filesystem>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

static void print_usage() {
    std::cout << "WSM — Windows Subsystem for macOS " << wsm::kWsmVersion << "\n"
              << "Usage:\n"
              << "Terminal mode (no app windows; like WSL):\n"
              << "  wsm setup --accept-macos-license   Install the macOS runtime without the setup window\n"
              << "  wsm start               Start (or resume) the macOS runtime and wait until it accepts SSH\n"
              << "  wsm stop                Shut the macOS runtime down\n"
              << "  wsm status              Show the runtime state, SSH port and open SSH sessions\n"
              << "  wsm shell [opts] [-c <script>]   Interactive macOS shell (or run a zsh script)\n"
              << "  wsm exec [opts] [--] <cmd> [args...]   Run one command in macOS; returns its exit code\n"
              << "      opts: --cd <macOS dir> | --home   (default: this Windows folder, under ~/Windows)\n"
              << "  wsm ssh-config [alias]  Print a ~/.ssh/config block (ssh, scp, rsync, editors)\n"
              << "  wsm repair-access [--force]   New SSH key for this account/PC (portable folder moved)\n"
              << "  wsm reims-ctl <args...>   WSM's reims-ctl on its VMs (e.g. set wsm-default --graphics vmware-svga)\n"
              << "\n"
              << "AI agents:\n"
              << "  wsm mcp [--only=a,b] [--disable=a,b]   Model Context Protocol server on stdio (docs/MCP.md)\n"
              << "  wsm remote [--lan] [--port N]   The Mac in a browser + MCP over HTTP (docs/REMOTE.md)\n"
              << "\n"
              << "Host and apps:\n"
              << "  wsm --version          Print the WSM version\n"
              << "  wsm doctor             Probe WHPX, Vulkan/GPU, storage, and host readiness\n"
              << "  wsm vm-cmd              Print the configured QEMU WHPX + reims-vgpu command\n"
              << "  wsm inspect <path>      Inspect a macOS .app bundle or Mach-O binary\n"
              << "  wsm apps                List registered macOS applications\n"
              << "  wsm import <path>       Import a macOS .app/.dmg/.pkg and create Start Menu shortcut\n"
              << "  wsm open <path>         Handle double-clicked .dmg/.pkg/.app from Windows Explorer\n"
              << "  wsm launch <bundle_id>  Auto-start WSM runtime and launch a registered macOS app\n"
              << "  wsm register-shell      Register .dmg, .pkg, .app double-click handlers in Windows\n"
              << "  wsm bench               Measure real DirectComposition full-frame & dirty-rect latency\n"
              << "  wsm compositor-verify   Verify hardware DirectComposition rootless surface\n"
              << "  wsm audio-verify        Verify WASAPI low-latency audio endpoint\n";
}

// ---------------------------------------------------------------- terminal mode

namespace term = wsm::terminal;

static std::wstring wide_of(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

static std::string utf8_of(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// argv as UTF-8 (main's argv is in the ANSI code page and loses other characters).
static std::vector<std::string> utf8_argv() {
    std::vector<std::string> out;
    int n = 0;
    LPWSTR* w = CommandLineToArgvW(GetCommandLineW(), &n);
    if (!w) return out;
    for (int i = 0; i < n; ++i) out.push_back(utf8_of(std::wstring(w[i])));
    LocalFree(w);
    return out;
}

static bool is_console(DWORD which) {
    DWORD mode = 0;
    return GetConsoleMode(GetStdHandle(which), &mode) != 0;
}

struct TerminalTarget {
    std::string root;
    std::string key;        // UTF-8
    int port = 2222;
    std::wstring ssh;       // ssh.exe
};

static bool terminal_target(TerminalTarget& t) {
    t.root = wsm::core::resolve_wsm_root();
    const auto ssh = wsm::runtime::find_ssh_tool("ssh", wsm::runtime::ssh_tool_directories());
    if (ssh.empty()) { std::cerr << "wsm: " << wsm::runtime::ssh_tools_missing_message() << "\n"; return false; }
    t.ssh = ssh.wstring();
    t.key = wsm::runtime::ssh_private_key_path(t.root);
    if (t.key.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(std::filesystem::path(t.root) / "runtime" / "config" / "guest" / "id_ed25519", ec))
            std::cerr << "wsm: this Windows account can't use the runtime's SSH key (it belongs to another\n"
                         "     account or PC). Replace it with: wsm repair-access\n";
        else
            std::cerr << "wsm: the macOS runtime's SSH key was not found under " << t.root
                      << ". Install the runtime first: wsm setup --accept-macos-license\n";
        return false;
    }
    t.port = wsm::runtime::runtime_ssh_port(t.root);
    return true;
}

// Ignore Ctrl+C/Ctrl+Break in wsm.exe while ssh runs: the console delivers them to ssh too,
// which forwards them (with -t) or ends the session. A handler, unlike SetConsoleCtrlHandler
// (nullptr, TRUE), isn't inherited by the child.
static BOOL WINAPI ignore_console_break(DWORD type) {
    return type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT;
}

// Runs ssh.exe and returns its exit code (the remote command's, or 255 for an SSH failure).
// quiet: no console I/O (readiness probes).
static int run_ssh(const TerminalTarget& t, bool tty, const std::string& remote, bool quiet,
                   const std::vector<std::string>& extra_options = {}) {
    std::vector<std::string> args = extra_options;
    for (auto& a : term::ssh_arguments(t.key, t.port, tty, remote)) args.push_back(a);
    std::wstring cmdline = wide_of(term::windows_quote(utf8_of(t.ssh)));
    for (const auto& a : args) cmdline += L" " + wide_of(term::windows_quote(a));

    STARTUPINFOW si{}; si.cb = sizeof(si);
    HANDLE nul = INVALID_HANDLE_VALUE;
    if (quiet) {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                          OPEN_EXISTING, 0, nullptr);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = si.hStdOutput = si.hStdError = nul;
    }
    PROCESS_INFORMATION pi{};
    // bInheritHandles: without STARTF_USESTDHANDLES the child uses this console/pipes as-is.
    if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE, quiet ? CREATE_NO_WINDOW : 0,
                        nullptr, nullptr, &si, &pi)) {
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        if (!quiet) std::cerr << "wsm: couldn't start ssh (error " << GetLastError() << ")\n";
        return 255;
    }
    if (!quiet) SetConsoleCtrlHandler(ignore_console_break, TRUE);
    WaitForSingleObject(pi.hProcess, INFINITE);
    if (!quiet) SetConsoleCtrlHandler(ignore_console_break, FALSE);
    DWORD code = 255;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    return static_cast<int>(code);
}

static bool setup_finished() {
    std::error_code ec;
    return std::filesystem::exists(term::setup_ready_marker(wsm::core::resolve_wsm_root()), ec);
}

static std::string runtime_state(std::string* status_json = nullptr) {
    auto r = wsm::daemon::get("/api/vm/status", 15000);
    if (!r.reached) return {};
    if (status_json) *status_json = r.body;
    return term::json_string(r.body, "state");
}

// Service up, runtime booted (or resumed), and macOS answering SSH.
static bool ensure_runtime(const TerminalTarget& t, bool announce) {
    if (!wsm::daemon::ensure_service()) {
        std::cerr << "wsm: couldn't start the WSM service (wsmd.exe next to wsm.exe)\n";
        return false;
    }
    std::string state = runtime_state();
    if (state == "not_installed") {
        std::cerr << "wsm: the macOS runtime isn't installed. Run: wsm setup --accept-macos-license\n";
        return false;
    }
    if (!setup_finished()) {
        // Booting an unfinished install as a runtime would interfere with setup.
        std::cerr << "wsm: macOS setup hasn't finished. Run: wsm setup --accept-macos-license\n";
        return false;
    }
    if (state == "ready") return true;
    if (state != "waiting_for_guest" && state != "setup_attention") {
        if (announce) std::cerr << "Starting the macOS runtime" << (state == "paused" ? " (resuming)" : "") << "...\n";
        auto r = wsm::daemon::post("/api/vm/start", {}, 15 * 60 * 1000);
        if (!r.reached || !term::json_bool(r.body, "ok")) {
            const auto err = term::json_string(r.body, "error");
            std::cerr << "wsm: the macOS runtime didn't start" << (err.empty() ? "" : ": " + err) << "\n";
            return false;
        }
        if (runtime_state() == "ready") return true;
    }
    // Booted, but macOS may still be coming up: SSH itself is the test.
    if (announce) std::cerr << "Waiting for macOS to accept SSH...\n";
    const ULONGLONG deadline = GetTickCount64() + 10ull * 60 * 1000;
    while (GetTickCount64() < deadline) {
        if (run_ssh(t, false, "true", true, {"-o", "ConnectTimeout=5"}) == 0) return true;
        Sleep(2000);
    }
    std::cerr << "wsm: macOS didn't accept SSH within 10 minutes. See: wsm status\n";
    return false;
}

struct ShellOptions {
    term::RemoteCommand remote;
    size_t first_command_arg = 0;   // exec: index in argv of the command
    bool ok = true;
};

// [--cd <dir> | --home] [-c <script>] [--]  -- default start directory: this Windows folder.
static ShellOptions parse_shell_options(const std::vector<std::string>& argv, size_t start, bool allow_script) {
    ShellOptions o;
    bool cwd_set = false;
    const size_t argc = argv.size();
    size_t i = start;
    for (; i < argc; ++i) {
        const std::string& a = argv[i];
        if (a == "--") { ++i; break; }
        if (a == "--home") { o.remote.cwd.clear(); cwd_set = true; continue; }
        if (a == "--cd" && i + 1 < argc) { o.remote.cwd = argv[++i]; cwd_set = true; continue; }
        if (allow_script && a == "-c" && i + 1 < argc) { o.remote.script = argv[++i]; continue; }
        if (!a.empty() && a[0] == '-' && a.size() > 1) {
            std::cerr << "wsm: unknown option " << a << "\n";
            o.ok = false;
            return o;
        }
        break;
    }
    o.first_command_arg = i;
    if (!cwd_set) {
        wchar_t cwd[32768]{};
        if (GetCurrentDirectoryW(32768, cwd)) {
            o.remote.cwd = term::guest_relative_path_of_windows(utf8_of(std::wstring(cwd)));
            o.remote.cwd_optional = true;
        }
    }
    return o;
}

static int cmd_shell() {
    const auto argv = utf8_argv();
    auto o = parse_shell_options(argv, 2, true);
    if (!o.ok) return 2;
    if (o.first_command_arg < argv.size()) { std::cerr << "wsm: shell takes no arguments; use wsm exec\n"; return 2; }
    TerminalTarget t;
    if (!terminal_target(t) || !ensure_runtime(t, true)) return 1;
    const bool tty = o.remote.script.empty() ? is_console(STD_INPUT_HANDLE)
                                             : is_console(STD_INPUT_HANDLE) && is_console(STD_OUTPUT_HANDLE);
    return run_ssh(t, tty, term::build_remote_command(o.remote), false);
}

static int cmd_exec() {
    const auto argv = utf8_argv();
    auto o = parse_shell_options(argv, 2, false);
    if (!o.ok) return 2;
    if (o.first_command_arg >= argv.size()) {
        std::cerr << "Usage: wsm exec [--cd <macOS dir> | --home] [--] <command> [args...]\n";
        return 2;
    }
    // A command run in the wrong folder can do damage (think `rm -rf build`): no fallback to ~.
    o.remote.cwd_optional = false;
    std::vector<std::string> command(argv.begin() + static_cast<std::ptrdiff_t>(o.first_command_arg), argv.end());
    o.remote.script = term::posix_join(command);
    TerminalTarget t;
    if (!terminal_target(t) || !ensure_runtime(t, true)) return 1;
    const bool tty = is_console(STD_INPUT_HANDLE) && is_console(STD_OUTPUT_HANDLE);
    return run_ssh(t, tty, term::build_remote_command(o.remote), false);
}

static int cmd_start() {
    TerminalTarget t;
    if (!terminal_target(t) || !ensure_runtime(t, true)) return 1;
    std::cout << "macOS runtime is ready (SSH 127.0.0.1:" << t.port << ")\n";
    return 0;
}

static int cmd_stop() {
    if (!wsm::daemon::service_running()) { std::cout << "The WSM service isn't running.\n"; return 0; }
    auto r = wsm::daemon::post("/api/vm/stop", {}, 5 * 60 * 1000);
    if (!r.reached || !term::json_bool(r.body, "ok")) {
        const auto err = term::json_string(r.body, "error");
        std::cerr << "wsm: couldn't stop the runtime" << (err.empty() ? "" : ": " + err) << "\n";
        return 1;
    }
    std::cout << "macOS runtime stopped.\n";
    return 0;
}

static void print_mode() {
    std::cout << "mode:         " << (wsm::core::portable_mode() ? "portable" : "installed") << " ("
              << wsm::core::resolve_wsm_root() << ")\n";
}

static int cmd_status() {
    if (!wsm::daemon::service_running()) {
        std::cout << "service:      not running (any terminal command starts it)\n";
        print_mode();
        return 3;
    }
    std::string json;
    const auto state = runtime_state(&json);
    std::cout << "service:      running\n";
    print_mode();
    std::cout << "runtime:      " << (state.empty() ? "unknown" : state) << "\n"
              << "ssh:          127.0.0.1:" << term::json_number(json, "ssh_port", 2222) << "\n"
              << "ssh sessions: " << term::json_number(json, "ssh_sessions") << "\n"
              << "app windows:  " << term::json_number(json, "open_windows") << "\n"
              << "resources:    " << term::json_number(json, "vcpus") << " vCPUs, "
              << term::json_number(json, "ram_mb") << " MB\n";
    const auto err = term::json_string(json, "last_error");
    if (!err.empty()) std::cout << "last error:   " << err << "\n";
    return state == "ready" ? 0 : 3;
}

static int cmd_ssh_config(int argc, char** argv) {
    TerminalTarget t;
    if (!terminal_target(t)) return 1;
    std::cout << term::ssh_config_block(argc >= 3 ? argv[2] : "wsm", t.key, t.port);
    return 0;
}

static std::string gigabytes(long long bytes) {
    char b[32];
    snprintf(b, sizeof(b), "%.1f GB", static_cast<double>(bytes) / 1e9);
    return b;
}

static int follow_setup_progress();

static int cmd_setup(int argc, char** argv) {
    bool accepted = false;
    for (int i = 2; i < argc; ++i) if (std::string(argv[i]) == "--accept-macos-license") accepted = true;
    if (!accepted) {
        std::cerr << "WSM setup downloads macOS from Apple and installs it in the runtime.\n"
                     "macOS is licensed by Apple under its Software License Agreement:\n"
                     "  https://www.apple.com/legal/sla/\n"
                     "Read it, then run: wsm setup --accept-macos-license\n";
        return 2;
    }
    if (!wsm::daemon::ensure_service()) { std::cerr << "wsm: couldn't start the WSM service\n"; return 1; }

    auto progress = wsm::daemon::get("/api/setup/progress");
    const auto state = runtime_state();
    const auto action = term::setup_action(term::json_bool(progress.body, "busy"),
                                           !state.empty() && state != "not_installed", setup_finished());
    if (action == term::SetupAction::AlreadyInstalled) {
        std::cout << "The macOS runtime is already installed (" << state << "). Try: wsm shell\n";
        return 0;
    }
    if (action == term::SetupAction::Resume) {
        std::cout << "Continuing the unfinished macOS setup (the installer and disk are kept).\n";
        auto begin = wsm::daemon::post("/api/setup/begin", "{\"license_accepted\":true}");
        if (!term::json_bool(begin.body, "ok")) {
            std::cerr << "wsm: setup didn't start: " << term::json_string(begin.body, "error") << "\n";
            return 1;
        }
    } else if (action == term::SetupAction::Begin) {
        auto plan = wsm::daemon::get("/api/setup/plan", 120000);
        if (!plan.reached) { std::cerr << "wsm: the WSM service didn't answer\n"; return 1; }
        const auto& p = plan.body;
        if (!term::json_bool(p, "whpx_ready")) {
            std::cerr << "wsm: " << term::json_string(p, "whpx_problem") << "\n";
            return 1;
        }
        const auto name = term::json_string(p, "macos_name");
        std::cout << "Installing " << (name.empty() ? "macOS" : name) << "\n"
                  << "  download:   " << gigabytes(term::json_number(p, "download_bytes")) << "\n"
                  << "  disk:       " << gigabytes(term::json_number(p, "disk_needed_bytes")) << " needed, "
                  << gigabytes(term::json_number(p, "free_bytes")) << " free on " << term::json_string(p, "drive")
                  << " (" << term::json_string(p, "drive_kind") << ")\n"
                  << "  storage:    " << term::json_string(p, "storage_path") << "\n"
                  << "  estimate:   about " << term::json_number(p, "minutes") << " minutes\n";
        if (term::json_bool(p, "emulated")) std::cout << "  note:       this PC runs macOS emulated; setup is much slower\n";
        auto begin = wsm::daemon::post("/api/setup/begin", "{\"license_accepted\":true}");
        if (!term::json_bool(begin.body, "ok")) {
            std::cerr << "wsm: setup didn't start: " << term::json_string(begin.body, "error") << "\n";
            return 1;
        }
    } else {
        std::cout << "Setup is already running; following its progress.\n";
    }
    return follow_setup_progress();
}

// Runs WSM's reims-ctl (VM settings such as --graphics, --cpus, --memory) with the environment
// wsmd gives it, so it sees WSM's VMs: without that it reports "no VM named wsm-default".
static int cmd_reims_ctl() {
    const std::string root = wsm::core::resolve_wsm_root();
    const std::string exe = root + "\\cache\\cargo\\bin\\reims-ctl.exe";
    std::error_code ec;
    if (!std::filesystem::exists(exe, ec)) {
        std::cerr << "wsm: reims-ctl isn't installed yet (" << exe << "). Run: wsm setup --accept-macos-license\n";
        return 1;
    }
    for (const auto& [name, value] : term::reims_ctl_environment(root, wsm::runtime::should_isolate_reims_registry(root)))
        SetEnvironmentVariableW(wide_of(name).c_str(), wide_of(value).c_str());
    const auto args = utf8_argv();
    std::string line = term::windows_quote(exe);
    for (size_t i = 2; i < args.size(); ++i) line += " " + term::windows_quote(args[i]);
    std::wstring wline = wide_of(line);
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, wline.data(), nullptr, nullptr, TRUE, 0, nullptr, wide_of(root).c_str(), &si, &pi)) {
        std::cerr << "wsm: couldn't run reims-ctl (error " << GetLastError() << ")\n";
        return 1;
    }
    SetConsoleCtrlHandler(ignore_console_break, TRUE);   // Ctrl+C goes to reims-ctl
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

// Prints setup (or repair) progress from wsmd until it ends. 0 on success.
static int follow_setup_progress() {
    std::cout << "(Ctrl+C stops following; the work continues in the WSM service.)\n";
    std::string last;
    for (;;) {
        auto r = wsm::daemon::get("/api/setup/progress");
        if (!r.reached) { std::cerr << "wsm: lost contact with the WSM service\n"; return 1; }
        const auto state = term::json_string(r.body, "state");
        const auto line = "[" + std::to_string(term::json_number(r.body, "percent")) + "%] " +
                          term::json_string(r.body, "title") +
                          (term::json_string(r.body, "detail").empty() ? "" : " - " + term::json_string(r.body, "detail"));
        if (line != last) { std::cout << line << "\n" << std::flush; last = line; }
        if (state == "ready") { std::cout << "macOS is ready. Try: wsm shell\n"; return 0; }
        if (state == "failed") { std::cerr << "wsm: setup failed: " << term::json_string(r.body, "error") << "\n"; return 1; }
        if (state == "idle" && !term::json_bool(r.body, "busy")) { std::cerr << "wsm: setup stopped\n"; return 1; }
        Sleep(2000);
    }
}

// Replaces the runtime's SSH key when this account can't use it (a portable folder from another
// PC or account, whose key was locked to that account): a new key, installed in macOS by WSM's
// first-boot repair (a Recovery boot; a few minutes). macOS, its apps and files are kept.
static int cmd_repair_access(int argc, char** argv) {
    namespace fs = std::filesystem;
    bool force = false;
    for (int i = 2; i < argc; ++i) if (std::string(argv[i]) == "--force") force = true;
    const auto root = wsm::core::resolve_wsm_root();
    const fs::path guest = fs::path(root) / "runtime" / "config" / "guest";
    std::error_code ec;
    if (!fs::exists(guest / "id_ed25519", ec)) {
        std::cerr << "wsm: no runtime key under " << root << ". Install the runtime: wsm setup --accept-macos-license\n";
        return 1;
    }
    if (!force && !wsm::runtime::ssh_private_key_path(root).empty()) {
        std::cout << "This account can already use the runtime's SSH key. Try: wsm shell\n"
                     "(--force replaces the key anyway.)\n";
        return 0;
    }
    if (!wsm::daemon::ensure_service()) { std::cerr << "wsm: couldn't start the WSM service\n"; return 1; }
    if (term::json_bool(wsm::daemon::get("/api/setup/progress").body, "busy")) {
        std::cerr << "wsm: setup is running; try again when it has finished\n";
        return 1;
    }
    SYSTEMTIME st; GetLocalTime(&st);
    char stamp[32];
    snprintf(stamp, sizeof(stamp), "%04d%02d%02d-%02d%02d%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    for (const char* name : {"id_ed25519", "id_ed25519.pub"}) {
        const fs::path from = guest / name;
        if (!fs::exists(from, ec)) continue;
        const fs::path to = guest / (std::string(name) + ".replaced-" + stamp);
        if (!MoveFileExW(from.c_str(), to.c_str(), 0)) {
            std::cerr << "wsm: couldn't move the old key aside (error " << GetLastError() << "). In an administrator\n"
                         "     terminal run these, then try again:\n"
                         "       takeown /f \"" << from.string() << "\"\n"
                         "       icacls \"" << from.string() << "\" /reset\n";
            return 1;
        }
    }
    const int port = wsm::runtime::runtime_ssh_port(root);
    std::cout << "Installing a new SSH key in macOS (WSM restarts the runtime into Recovery for this)...\n";
    auto r = wsm::daemon::post("/api/setup/repair", "wsm-default " + std::to_string(port));
    if (!term::json_bool(r.body, "ok")) {
        std::cerr << "wsm: the repair didn't start: " << term::json_string(r.body, "error") << "\n";
        return 1;
    }
    return follow_setup_progress();
}

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();
        return 0;
    }

    std::string cmd = argv[1];

    if (cmd == "help" || cmd == "--help" || cmd == "-h") { print_usage(); return 0; }
    if (cmd == "version" || cmd == "--version" || cmd == "-v") { std::cout << wsm::kWsmVersion << "\n"; return 0; }
    if (cmd == "shell") return cmd_shell();
    if (cmd == "exec") return cmd_exec();
    if (cmd == "start") return cmd_start();
    if (cmd == "stop") return cmd_stop();
    if (cmd == "status") return cmd_status();
    if (cmd == "reims-ctl") return cmd_reims_ctl();
    if (cmd == "ssh-config") return cmd_ssh_config(argc, argv);
    if (cmd == "setup") return cmd_setup(argc, argv);
    if (cmd == "repair-access") return cmd_repair_access(argc, argv);
    if (cmd == "mcp") return wsm::mcp::run_stdio(argc, argv);
    if (cmd == "remote") return wsm::remote::run(argc, argv);

    if (cmd == "snap-manager" && argc >= 3) {
        // Dev aid: captures the WSM Manager window (including WebView2 content) to a BMP.
        HWND h = FindWindowW(L"WsmNativeManagerWindow", nullptr);
        if (!h) { std::cerr << "WSM window not found\n"; return 1; }
        ShowWindow(h, SW_RESTORE); SetForegroundWindow(h); Sleep(500);
        RECT r{}; GetWindowRect(h, &r);
        int w = r.right - r.left, hh = r.bottom - r.top;
        HDC screen = GetDC(nullptr), mem = CreateCompatibleDC(screen);
        HBITMAP bmp = CreateCompatibleBitmap(screen, w, hh);
        SelectObject(mem, bmp);
        BitBlt(mem, 0, 0, w, hh, screen, r.left, r.top, SRCCOPY);
        BITMAPINFOHEADER bi{sizeof(bi), w, -hh, 1, 24, BI_RGB};
        int stride = ((w * 3 + 3) & ~3);
        std::vector<char> px(static_cast<size_t>(stride) * hh);
        GetDIBits(mem, bmp, 0, hh, px.data(), reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS);
        BITMAPFILEHEADER fh{0x4D42, static_cast<DWORD>(sizeof(fh) + sizeof(bi) + px.size()), 0, 0, sizeof(fh) + sizeof(bi)};
        std::ofstream f(argv[2], std::ios::binary);
        f.write(reinterpret_cast<char*>(&fh), sizeof(fh)); f.write(reinterpret_cast<char*>(&bi), sizeof(bi)); f.write(px.data(), px.size());
        DeleteObject(bmp); DeleteDC(mem); ReleaseDC(nullptr, screen);
        std::cout << w << "x" << hh << "\n";
        return 0;
    }

    if (cmd == "qmp" && argc >= 3) {
        // Dev aid: sends each argument as one raw QMP command on the runtime's socket.
        wsm::core::QmpUnixClient qmp;
        int rc = 0;
        for (int i = 2; i < argc; ++i) {
            std::string resp;
            bool ok = qmp.execute(argv[i], resp, 5000);
            std::cout << resp << "\n";
            if (!ok) rc = 1;
            Sleep(60);
        }
        return rc;
    }

    if (cmd == "qmp-reset-hold" && argc >= 4) {
        // Resets the runtime and keeps a key combination pressed through firmware start, e.g.
        // "meta_l+r" for OpenCore's Recovery hotkey. Usage: wsm qmp-reset-hold <combo> <seconds>
        wsm::core::QmpUnixClient qmp;
        std::string resp;
        std::string keys;
        std::string combo = argv[2];
        size_t start = 0;
        while (start <= combo.size()) {
            size_t plus = combo.find('+', start);
            std::string k = combo.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
            keys += std::string(keys.empty() ? "" : ",") + "{\"type\":\"qcode\",\"data\":\"" + k + "\"}";
            if (plus == std::string::npos) break;
            start = plus + 1;
        }
        qmp.execute("{\"execute\":\"system_reset\"}", resp);
        DWORD until = GetTickCount() + static_cast<DWORD>(atof(argv[3]) * 1000);
        int sent = 0;
        while (GetTickCount() < until) {
            qmp.execute("{\"execute\":\"send-key\",\"arguments\":{\"keys\":[" + keys + "],\"hold-time\":250}}", resp, 1500);
            ++sent;
        }
        std::cout << "reset, held " << combo << " (" << sent << " presses)\n";
        return 0;
    }

    if (cmd == "relink-shortcuts") {
        // Re-creates every installed app's Start menu and Desktop shortcuts (used after upgrades).
        wsm::runtime::AppRegistry reg;
        reg.load();
        for (const auto& a : reg.list()) {
            wsm::runtime::remove_app_shortcuts(a.name, a.id);
            std::string ico = wsm::core::resolve_wsm_root() + "\\runtime\\apps\\icons\\" + a.id + ".ico";
            if (!std::filesystem::exists(ico) && !a.icon_path.empty()) wsm::runtime::convert_icns_to_ico(a.icon_path, ico);
            std::string lnk;
            bool ok = wsm::runtime::create_app_start_menu_shortcut(a.name, a.id, ico, lnk);
            std::cout << (ok ? "linked  " : "FAILED  ") << a.name << "  " << lnk << "\n";
        }
        std::error_code ec;
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &p))) {
            std::filesystem::path old = std::filesystem::path(p) / L"WSM Apps";
            if (std::filesystem::is_empty(old, ec)) std::filesystem::remove(old, ec);
        }
        CoTaskMemFree(p);
        return 0;
    }

    if (cmd == "hide-runtime-windows") {
        // The macOS runtime must never be visible to the user: hide any window owned by QEMU.
        std::vector<DWORD> pids;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        PROCESSENTRY32W pe{}; pe.dwSize = sizeof(pe);
        if (snap != INVALID_HANDLE_VALUE && Process32FirstW(snap, &pe)) {
            do { if (_wcsicmp(pe.szExeFile, L"qemu-system-x86_64.exe") == 0) pids.push_back(pe.th32ProcessID); }
            while (Process32NextW(snap, &pe));
        }
        if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
        struct Ctx { std::vector<DWORD>* pids; int n; } ctx{&pids, 0};
        EnumWindows([](HWND h, LPARAM l) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(l);
            DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
            // Hiding the window stalls reims-vgpu's presenter (no swapchain -> the guest display stops).
            // Instead keep it shown but off-screen, out of the taskbar and Alt+Tab, and click-through.
            for (DWORD p : *c->pids) if (p == pid) {
                wchar_t cls[64]{}; GetClassNameW(h, cls, 64);
                if (wcscmp(cls, L"IME") == 0 || wcscmp(cls, L"MSCTFIME UI") == 0) continue;
                LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
                ex = (ex | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT) & ~WS_EX_APPWINDOW;
                SetWindowLongPtrW(h, GWL_EXSTYLE, ex);
                RECT r{}; GetWindowRect(h, &r);
                SetWindowPos(h, HWND_BOTTOM, -32000, -32000, r.right - r.left, r.bottom - r.top,
                             SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
                c->n++;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
        std::cout << "Hidden " << ctx.n << " runtime window(s) across " << pids.size() << " runtime process(es).\n";
        return 0;
    }

    if (cmd == "doctor") {
        auto report = wsm::core::probe_host_system(wsm::core::resolve_wsm_root() + "");
        std::cout << wsm::core::host_report_to_json(report) << "\n";
        return (report.whpx.partition_create_verified && report.primary_gpu.vulkan_supported) ? 0 : 1;
    }

    if (cmd == "vm-cmd") {
        wsm::core::VmManager vm;
        wsm::core::VmConfig cfg;
        std::cout << vm.build_qemu_command(cfg) << "\n";
        return 0;
    }

    if (cmd == "inspect" && argc >= 3) {
        wsm::runtime::AppBundleInfo info;
        std::string err;
        if (!wsm::runtime::inspect_macos_app(argv[2], info, err)) {
            std::cerr << "Error: " << err << "\n";
            return 1;
        }
        std::cout << "Name:       " << info.name << "\n"
                  << "Bundle ID:  " << info.id << "\n"
                  << "Version:    " << info.version << "\n"
                  << "Min macOS:  " << info.min_macos << "\n"
                  << "Arch:       " << wsm::runtime::arch_to_string(info.arch) << "\n"
                  << "ARM64 JIT:  " << (info.requires_arm64_translation ? "required" : "native x86_64") << "\n"
                  << "Executable: " << info.executable_path << "\n";
        return 0;
    }

    if (cmd == "apps") {
        wsm::runtime::AppRegistry reg;
        reg.load();
        std::cout << reg.to_json();
        return 0;
    }

    if (cmd == "import" && argc >= 3) {
        wsm::runtime::AppRegistry reg;
        reg.load();
        wsm::runtime::AppBundleInfo info;
        std::string err;
        if (!reg.register_app(argv[2], info, err)) {
            std::cerr << "Import failed: " << err << "\n";
            return 1;
        }
        std::string ico_out = wsm::core::resolve_wsm_root() + "\\runtime\\apps\\icons\\" + info.id + ".ico";
        if (!info.icon_path.empty()) {
            wsm::runtime::convert_icns_to_ico(info.icon_path, ico_out);
        }
        std::string lnk_path;
        wsm::runtime::create_app_start_menu_shortcut(info.name, info.id, ico_out, lnk_path);
        std::cout << "Imported: " << info.name << " (" << info.id << ") ["
                  << wsm::runtime::arch_to_string(info.arch) << "]\n"
                  << "Start Menu: " << lnk_path << "\n";
        return 0;
    }

    if (cmd == "open" && argc >= 3) {
        // Double-click handler for .dmg / .pkg / .app from Windows Explorer
        wsm::runtime::AppRegistry reg;
        reg.load();
        wsm::runtime::AppBundleInfo info;
        std::string err;
        if (!reg.register_app(argv[2], info, err)) {
            std::cerr << "Open failed: " << err << "\n";
            return 1;
        }
        std::string ico_out = wsm::core::resolve_wsm_root() + "\\runtime\\apps\\icons\\" + info.id + ".ico";
        if (!info.icon_path.empty()) wsm::runtime::convert_icns_to_ico(info.icon_path, ico_out);
        std::string lnk;
        wsm::runtime::create_app_start_menu_shortcut(info.name, info.id, ico_out, lnk);
        std::cout << "Registered & ready to launch: " << info.name << " (" << info.id << ")\n";
        return 0;
    }

    if (cmd == "register-shell") {
        std::string err;
        if (!wsm::runtime::register_windows_shell_associations(wsm::core::resolve_wsm_root() + "\\build\\native\\bin\\wsm.exe", err)) {
            std::cerr << "Shell registration failed: " << err << "\n";
            return 1;
        }
        std::cout << "Registered Windows Explorer double-click handlers for .dmg, .pkg, and .app (HKCU).\n";
        return 0;
    }

    if (cmd == "qmp-status") {
        wsm::core::QmpUnixClient qmp;
        std::string resp;
        if (!qmp.execute("{\"execute\":\"query-status\"}", resp)) {
            std::cerr << "QMP AF_UNIX query failed: " << resp << "\n";
            return 1;
        }
        std::cout << resp << "\n";
        return 0;
    }

    if (cmd == "qmp-type" && argc >= 3) {
        wsm::core::QmpUnixClient qmp;
        // Send Ctrl+C first to clear any partial bash line
        std::string resp;
        qmp.execute("{\"execute\":\"send-key\",\"arguments\":{\"keys\":[{\"type\":\"qcode\",\"data\":\"ctrl\"},{\"type\":\"qcode\",\"data\":\"c\"}],\"hold-time\":40}}", resp);
        Sleep(200);
        qmp.type_ascii_text(std::string(argv[2]) + "\n");
        std::cout << "Cleared prompt and typed command into guest via AF_UNIX QMP.\n";
        return 0;
    }

    if (cmd == "qmp-dump" && argc >= 3) {
        wsm::core::QmpUnixClient qmp;
        std::string ppm = wsm::core::resolve_wsm_root() + "\\cache\\tmp\\cli_screendump.ppm";
        std::string err;
        if (!qmp.capture_screendump_ppm(ppm, err)) {
            std::cerr << "QMP screendump failed: " << err << "\n";
            return 1;
        }
        std::vector<uint8_t> bmp;
        if (!wsm::core::ppm_file_to_bmp_bytes(ppm, bmp)) {
            std::cerr << "PPM -> BMP conversion failed\n";
            return 1;
        }
        std::ofstream f(argv[2], std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(bmp.data()), bmp.size());
        std::cout << "Captured headless setup frame to " << argv[2] << " (" << bmp.size() << " bytes)\n";
        return 0;
    }

    if (cmd == "bench") {
        wsm::compositor::RootlessCompositor comp;
        std::string err;
        if (!comp.start({}, err)) {
            std::cerr << "Compositor start failed: " << err << "\n";
            return 1;
        }
        std::cout << "Benchmarking DirectComposition on " << comp.gpu_adapter_name() << " (1920x1080, 120 frames)...\n";
        auto full = comp.benchmark_present(1920, 1080, 120, false);
        auto dirty = comp.benchmark_present(1920, 1080, 120, true);
        std::cout << "  Full-frame 1080p : avg=" << full.avg_us << " us, p50=" << full.p50_us
                  << " us, p99=" << full.p99_us << " us (" << full.fps << " FPS)\n"
                  << "  Dirty-rect 128x64: avg=" << dirty.avg_us << " us, p50=" << dirty.p50_us
                  << " us, p99=" << dirty.p99_us << " us (" << dirty.fps << " FPS)\n";
        comp.stop();
        return 0;
    }

    if (cmd == "compositor-verify") {
        wsm::compositor::RootlessCompositor comp;
        std::string err;
        if (!comp.start({}, err)) {
            std::cerr << "Compositor start failed: " << err << "\n";
            return 1;
        }
        std::cout << "DirectComposition initialized on GPU: " << comp.gpu_adapter_name() << "\n";

        wsm::proto::WindowDescriptor desc{};
        desc.window_id = 1001;
        desc.pid = GetCurrentProcessId();
        desc.bounds = {120, 120, 640, 360};
        desc.visible = 1;
        comp.create_or_update_window(desc, "WSM DirectComposition Hardware Surface Check");
        Sleep(150);

        std::vector<uint8_t> pixels(640u * 360u * 4u, 0xFF);
        for (uint32_t y = 0; y < 360; ++y) {
            for (uint32_t x = 0; x < 640; ++x) {
                size_t idx = (y * 640u + x) * 4u;
                pixels[idx + 0] = static_cast<uint8_t>((x * 255) / 640); // B
                pixels[idx + 1] = static_cast<uint8_t>((y * 255) / 360); // G
                pixels[idx + 2] = 48;                                    // R
                pixels[idx + 3] = 255;                                   // A
            }
        }
        bool presented = comp.present_bgra_frame(1001, 640, 360, 640 * 4, pixels.data());
        auto wins = comp.list_windows();
        std::cout << "Presented hardware frame: " << (presented ? "OK" : "FAIL")
                  << " | Active windows: " << wins.size() << "\n";
        Sleep(250);
        comp.destroy_window(1001);
        Sleep(100);
        comp.stop();
        return presented ? 0 : 1;
    }

    if (cmd == "audio-verify") {
        wsm::services::WasapiAudioBridge audio;
        if (!audio.initialize(48000, 2)) {
            std::cerr << "WASAPI initialization failed.\n";
            return 1;
        }
        std::cout << "WASAPI initialized on endpoint: " << audio.device_name() << "\n";
        std::vector<float> silence(480 * 2, 0.0f);
        bool ok = audio.write_float_pcm(silence.data(), 480);
        std::cout << "PCM buffer submission: " << (ok ? "OK" : "FAIL") << "\n";
        audio.shutdown();
        return ok ? 0 : 1;
    }

    print_usage();
    return 1;
}
