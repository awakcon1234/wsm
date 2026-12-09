// wsm mcp: a Model Context Protocol server on stdio that lets AI agents work in the macOS
// runtime: run commands and background jobs, manage files, move files between Windows and
// macOS, see the screen and drive the mouse and keyboard, control apps, and build, sign and
// test with Xcode and the iOS Simulator. See docs/MCP.md.
//
// This file: the plumbing (processes, SSH, runtime readiness, the server loop) and the core
// tools (runtime, commands, jobs, files, transfers). mcp_tools_gui.cpp and mcp_tools_dev.cpp
// add the rest.

#include "mcp_internal.hpp"

#include "wsm/daemon_client.hpp"
#include "wsm/mcp_image.hpp"
#include "wsm/mcp_server.hpp"
#include "wsm/paths.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/ssh_port.hpp"
#include "wsm/ssh_private_key.hpp"
#include "wsm/ssh_tools.hpp"
#include "wsm/terminal.hpp"
#include "wsm/version.hpp"

#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

namespace wsm::mcp {

// =====================================================================================
// text helpers
// =====================================================================================

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(std::max(n, 0)), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string q(const std::string& s) { return wsm::terminal::posix_quote(s); }

std::string trim(const std::string& s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::vector<std::string> split_lines(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == '\n') { if (!cur.empty() && cur.back() == '\r') cur.pop_back(); out.push_back(cur); cur.clear(); }
        else cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

std::string clip(const std::string& s, size_t max_chars) {
    if (max_chars == 0 || s.size() <= max_chars) return s;
    const size_t head = max_chars / 4, tail = max_chars - head;
    return s.substr(0, head) + "\n... [" + std::to_string(s.size() - head - tail) + " bytes omitted] ...\n" +
           s.substr(s.size() - tail);
}

static void pretty(const Value& v, std::string& out, int indent) {
    const std::string pad(static_cast<size_t>(indent) * 2, ' ');
    if (v.is_object() && v.size()) {
        out += "{\n";
        for (size_t i = 0; i < v.keys().size(); ++i) {
            out += pad + "  " + Value(v.keys()[i]).dump() + ": ";
            pretty(v.value_at(i), out, indent + 1);
            out += i + 1 < v.keys().size() ? ",\n" : "\n";
        }
        out += pad + "}";
    } else if (v.is_array() && v.size()) {
        bool simple = true;
        for (const auto& e : v.items()) if (e.is_object() || e.is_array()) simple = false;
        if (simple && v.dump().size() < 100) { out += v.dump(); return; }
        out += "[\n";
        for (size_t i = 0; i < v.size(); ++i) {
            out += pad + "  ";
            pretty(v.at(i), out, indent + 1);
            out += i + 1 < v.size() ? ",\n" : "\n";
        }
        out += pad + "]";
    } else {
        out += v.dump();
    }
}

std::string json_text(const Value& v) {
    std::string out;
    pretty(v, out, 0);
    return out;
}

ToolResult result_with(const std::string& text, Value structured) {
    ToolResult r = ToolResult::text(text);
    r.structured = std::move(structured);
    return r;
}

// =====================================================================================
// paths
// =====================================================================================

static bool is_windows_path(const std::string& p) {
    return p.size() >= 2 && p[1] == ':' && std::isalpha(static_cast<unsigned char>(p[0])) &&
           (p.size() == 2 || p[2] == '\\' || p[2] == '/');
}

std::string gpath(const std::string& raw) {
    const std::string p = trim(raw);
    if (p.empty() || p == "~") return "\"$HOME\"";
    if (p.rfind("~/", 0) == 0) return "\"$HOME\"/" + q(p.substr(2));
    if (is_windows_path(p)) {
        const std::string rel = wsm::terminal::guest_relative_path_of_windows(p);
        if (rel.empty()) throw ToolError("Can't map the Windows path '" + p + "' into macOS");
        return "\"$HOME\"/" + q(rel);
    }
    if (p.rfind("\\\\", 0) == 0) throw ToolError("Network (UNC) paths aren't reachable from macOS: " + p);
    if (p[0] == '/') return q(p);
    return "\"$HOME\"/" + q(p);
}

std::string windows_path_of_guest(const std::string& guest_path) {
    std::string p = guest_path;
    for (const char* prefix : {"~/Windows/", "/Users/wsm/Windows/", "Windows/"}) {
        if (p.rfind(prefix, 0) == 0) {
            const std::string rest = p.substr(std::strlen(prefix));
            if (rest.empty() || !std::isalpha(static_cast<unsigned char>(rest[0])) || (rest.size() > 1 && rest[1] != '/')) return {};
            std::string win = std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(rest[0])))) + ":\\";
            if (rest.size() > 2) win += rest.substr(2);
            for (auto& c : win) if (c == '/') c = '\\';
            return win;
        }
    }
    return {};
}

std::string wsm_root() {
    static const std::string root = wsm::core::resolve_wsm_root();
    return root;
}

std::string scratch_dir() {
    const fs::path d = fs::path(wsm_root()) / "cache" / "tmp" / "mcp";
    std::error_code ec;
    fs::create_directories(d, ec);
    return d.string();
}

static std::string unique_token(const char* prefix) {
    static std::atomic<unsigned> counter{0};
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s%04d%02d%02d-%02d%02d%02d-%lu%u", prefix, st.wYear, st.wMonth, st.wDay, st.wHour,
                  st.wMinute, st.wSecond, static_cast<unsigned long>(GetCurrentProcessId() % 1000), ++counter);
    return buf;
}

// =====================================================================================
// processes
// =====================================================================================

static HANDLE kill_job() {
    // Everything the server starts ends with it (port forwards, keep-awake, stuck commands).
    static HANDLE job = [] {
        HANDLE j = CreateJobObjectW(nullptr, nullptr);
        if (j) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
            info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(j, JobObjectExtendedLimitInformation, &info, sizeof(info));
        }
        return j;
    }();
    return job;
}

std::wstring command_line(const std::wstring& exe, const std::vector<std::string>& args) {
    std::wstring cmd = widen(wsm::terminal::windows_quote(narrow(exe)));
    for (const auto& a : args) cmd += L" " + widen(wsm::terminal::windows_quote(a));
    return cmd;
}

namespace {
struct Handle {
    HANDLE h = nullptr;
    Handle() = default;
    explicit Handle(HANDLE v) : h(v == INVALID_HANDLE_VALUE ? nullptr : v) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { reset(); }
    void reset(HANDLE v = nullptr) { if (h) CloseHandle(h); h = v == INVALID_HANDLE_VALUE ? nullptr : v; }
    HANDLE release() { HANDLE v = h; h = nullptr; return v; }
};

HANDLE inheritable_dup(HANDLE src) {
    HANDLE out = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), src, GetCurrentProcess(), &out, 0, TRUE, DUPLICATE_SAME_ACCESS)) return nullptr;
    return out;
}
} // namespace

ProcResult run_process(const std::wstring& cmdline, const ProcOptions& o) {
    ProcResult r;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    Handle in_r, in_w, out_r, out_w, err_r, err_w, child_in, child_out;

    if (o.stdin_file) {
        child_in.reset(inheritable_dup(o.stdin_file));
    } else if (!o.stdin_data.empty()) {
        HANDLE a = nullptr, b = nullptr;
        if (CreatePipe(&a, &b, &sa, 0)) { in_r.reset(a); in_w.reset(b); SetHandleInformation(b, HANDLE_FLAG_INHERIT, 0); }
    } else {
        child_in.reset(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr));
    }
    if (o.stdout_file) {
        child_out.reset(inheritable_dup(o.stdout_file));
    } else {
        HANDLE a = nullptr, b = nullptr;
        if (CreatePipe(&a, &b, &sa, 0)) { out_r.reset(a); out_w.reset(b); SetHandleInformation(a, HANDLE_FLAG_INHERIT, 0); }
    }
    {
        HANDLE a = nullptr, b = nullptr;
        if (CreatePipe(&a, &b, &sa, 0)) { err_r.reset(a); err_w.reset(b); SetHandleInformation(a, HANDLE_FLAG_INHERIT, 0); }
    }
    const HANDLE h_in = in_r.h ? in_r.h : child_in.h;
    const HANDLE h_out = out_w.h ? out_w.h : child_out.h;
    const HANDLE h_err = err_w.h;
    if (!h_in || !h_out || !h_err) { r.start_error = "couldn't create pipes"; return r; }

    // Only these handles go to the child: concurrent tool calls must not leak pipes into each
    // other's processes (a leaked write end keeps a reader waiting forever).
    std::vector<HANDLE> inherit = {h_in};
    if (h_out != h_in) inherit.push_back(h_out);
    if (h_err != h_in && h_err != h_out) inherit.push_back(h_err);
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<char> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) ||
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit.data(), inherit.size() * sizeof(HANDLE),
                                   nullptr, nullptr)) {
        r.start_error = "couldn't prepare the process";
        return r;
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = h_in;
    si.StartupInfo.hStdOutput = h_out;
    si.StartupInfo.hStdError = h_err;
    si.lpAttributeList = attrs;

    // Its own job too, so a timeout or cancel ends whatever the command started.
    Handle own_job(CreateJobObjectW(nullptr, nullptr));
    if (own_job.h) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(own_job.h, JobObjectExtendedLimitInformation, &info, sizeof(info));
    }

    std::wstring cmd = cmdline;
    PROCESS_INFORMATION pi{};
    const DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT;
    std::wstring env = o.environment;
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, flags,
                                   env.empty() ? nullptr : env.data(), o.cwd.empty() ? nullptr : o.cwd.c_str(),
                                   &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    if (!ok) {
        r.start_error = "couldn't start the process (Windows error " + std::to_string(GetLastError()) + ")";
        return r;
    }
    if (kill_job()) AssignProcessToJobObject(kill_job(), pi.hProcess);
    if (own_job.h) AssignProcessToJobObject(own_job.h, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    Handle process(pi.hProcess);
    r.started = true;
    // The child has its copies now.
    in_r.reset(); out_w.reset(); err_w.reset(); child_in.reset(); child_out.reset();

    std::mutex progress_mu;
    auto last_report = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    std::string partial;
    auto on_data = [&](const char* data, DWORD n) {
        if (!o.progress || !o.ctx) return;
        std::lock_guard<std::mutex> l(progress_mu);
        partial.append(data, n);
        const auto nl = partial.find_last_of('\n');
        if (nl == std::string::npos) { if (partial.size() > 4096) partial.erase(0, partial.size() - 4096); return; }
        const auto start = partial.find_last_of('\n', nl == 0 ? 0 : nl - 1);
        const std::string line = trim(partial.substr(start == std::string::npos ? 0 : start + 1, nl - (start == std::string::npos ? 0 : start + 1)));
        partial.erase(0, nl + 1);
        const auto now = std::chrono::steady_clock::now();
        if (!line.empty() && now - last_report > std::chrono::milliseconds(1500)) {
            last_report = now;
            o.ctx->report(json::sanitize_utf8(line.substr(0, 300)));
        }
    };
    auto reader = [&](HANDLE h, std::string& sink, unsigned long long& total) {
        char buf[65536];
        DWORD n = 0;
        while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n > 0) {
            total += n;
            if (sink.size() < o.capture_limit) sink.append(buf, std::min<size_t>(n, o.capture_limit - sink.size()));
            on_data(buf, n);
        }
    };
    std::thread t_out, t_err, t_in;
    if (out_r.h) t_out = std::thread(reader, out_r.h, std::ref(r.out), std::ref(r.out_bytes));
    t_err = std::thread(reader, err_r.h, std::ref(r.err), std::ref(r.err_bytes));
    if (in_w.h) {
        HANDLE w = in_w.release();
        t_in = std::thread([w, &o] {
            size_t off = 0;
            while (off < o.stdin_data.size()) {
                DWORD n = 0;
                const DWORD chunk = static_cast<DWORD>(std::min<size_t>(o.stdin_data.size() - off, 1u << 20));
                if (!WriteFile(w, o.stdin_data.data() + off, chunk, &n, nullptr) || n == 0) break;
                off += n;
            }
            CloseHandle(w);
        });
    }

    const auto t0 = std::chrono::steady_clock::now();
    bool killed = false;
    for (;;) {
        if (WaitForSingleObject(process.h, 100) == WAIT_OBJECT_0) break;
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (o.ctx && o.ctx->is_cancelled()) r.cancelled = true;
        else if (o.timeout_s > 0 && elapsed > o.timeout_s) r.timed_out = true;
        if (r.cancelled || r.timed_out) {
            if (own_job.h) TerminateJobObject(own_job.h, 1);
            TerminateProcess(process.h, 1);
            WaitForSingleObject(process.h, 5000);
            killed = true;
            break;
        }
    }
    DWORD code = 0;
    GetExitCodeProcess(process.h, &code);
    r.exit_code = static_cast<int>(code);
    // Whatever the command left running (on Windows) would hold our pipes open.
    if (own_job.h) TerminateJobObject(own_job.h, 0);
    if (t_in.joinable()) t_in.join();
    if (t_out.joinable()) t_out.join();
    if (t_err.joinable()) t_err.join();
    r.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (killed && o.on_kill) o.on_kill();
    return r;
}

// =====================================================================================
// the guest
// =====================================================================================

const char* kShellKillTree =
    "killtree() { local p=$1 s=${2:-TERM} c; for c in $(pgrep -P \"$p\" 2>/dev/null); do killtree \"$c\" \"$s\"; done; "
    "kill -\"$s\" \"$p\" 2>/dev/null; }\n";

namespace {
struct Target {
    std::wstring ssh;
    std::string key;
    int port = 2222;
};

std::mutex g_target_mu;
Target g_target;
ULONGLONG g_target_until = 0;

Target target() {
    std::lock_guard<std::mutex> l(g_target_mu);
    if (GetTickCount64() < g_target_until && !g_target.key.empty()) return g_target;
    Target t;
    const auto ssh = wsm::runtime::find_ssh_tool("ssh", wsm::runtime::ssh_tool_directories());
    if (ssh.empty()) throw ToolError(wsm::runtime::ssh_tools_missing_message());
    t.ssh = ssh.wstring();
    const std::string root = wsm_root();
    t.key = wsm::runtime::ssh_private_key_path(root);
    if (t.key.empty()) {
        std::error_code ec;
        if (fs::exists(fs::path(root) / "runtime" / "config" / "guest" / "id_ed25519", ec))
            throw ToolError("This Windows account can't use the runtime's SSH key (it belongs to another account or PC). "
                            "Run 'wsm repair-access' in a terminal to replace it.");
        throw ToolError("The macOS runtime isn't installed yet: call the runtime tool with action=setup "
                        "(after the user accepts the macOS license).");
    }
    t.port = wsm::runtime::runtime_ssh_port(root);
    g_target = t;
    g_target_until = GetTickCount64() + 60000;
    return t;
}

std::wstring ssh_command(const Target& t, const std::string& remote, int connect_timeout = 15) {
    std::vector<std::string> args = {"-o", "ConnectTimeout=" + std::to_string(connect_timeout)};
    for (auto& a : wsm::terminal::ssh_arguments(t.key, t.port, false, remote)) args.push_back(a);
    return command_line(t.ssh, args);
}

std::mutex g_ready_mu;
ULONGLONG g_ready_until = 0;
std::atomic<ULONGLONG> g_last_activity{0};

bool ssh_connect_failure(const ProcResult& r) {
    if (r.exit_code != 255) return false;
    for (const char* s : {"Connection refused", "Connection timed out", "timed out", "Connection reset",
                          "Connection closed", "kex_exchange_identification", "No route", "Could not resolve"})
        if (r.err.find(s) != std::string::npos) return true;
    return false;
}

std::string daemon_state(std::string* body = nullptr) {
    auto r = wsm::daemon::get("/api/vm/status", 15000);
    if (!r.reached) return {};
    if (body) *body = r.body;
    Value v;
    if (Value::parse(r.body, v)) return v.get_string("state");
    return wsm::terminal::json_string(r.body, "state");
}

void invalidate_ready() {
    std::lock_guard<std::mutex> l(g_ready_mu);
    g_ready_until = 0;
}
} // namespace

void note_activity() { g_last_activity = GetTickCount64(); }

static bool setup_finished() {
    std::error_code ec;
    return std::filesystem::exists(wsm::terminal::setup_ready_marker(wsm_root()), ec);
}

void ensure_runtime(CallContext* ctx) {
    std::lock_guard<std::mutex> l(g_ready_mu);
    if (GetTickCount64() < g_ready_until) return;
    if (!wsm::daemon::ensure_service()) throw ToolError("Couldn't start the WSM service (wsmd.exe next to wsm.exe).");
    std::string state = daemon_state();
    if (state == "not_installed")
        throw ToolError("The macOS runtime isn't installed yet: call the runtime tool with action=setup "
                        "(after the user accepts the macOS license).");
    if (!setup_finished())
        throw ToolError("macOS setup hasn't finished: call the runtime tool with action=setup to continue it, "
                        "or action=setup_progress to follow a setup that is running.");
    if (state != "ready" && state != "waiting_for_guest" && state != "setup_attention") {
        if (ctx) ctx->report(state == "paused" ? "Resuming the macOS runtime" : "Starting the macOS runtime");
        auto r = wsm::daemon::post("/api/vm/start", {}, 15 * 60 * 1000);
        Value v;
        Value::parse(r.body, v);
        if (!r.reached || !v.get_bool("ok"))
            throw ToolError("The macOS runtime didn't start" + (v.get_string("error").empty() ? std::string(".") : ": " + v.get_string("error")));
    }
    // Running: macOS may still be booting, and SSH answering is the test.
    const Target t = target();
    const ULONGLONG deadline = GetTickCount64() + 10ull * 60 * 1000;
    bool told = false;
    while (GetTickCount64() < deadline) {
        if (ctx && ctx->is_cancelled()) throw ToolError("Cancelled while waiting for macOS.");
        ProcOptions po;
        po.timeout_s = 20;
        const ProcResult r = run_process(ssh_command(t, "true", 5), po);
        if (r.started && r.exit_code == 0) {
            g_ready_until = GetTickCount64() + 20000;
            return;
        }
        if (r.exit_code == 255 && r.err.find("Permission denied") != std::string::npos)
            throw ToolError("macOS refused the runtime's SSH key. Run 'wsm repair-access' in a terminal.");
        if (!told && ctx) { ctx->report("Waiting for macOS to accept SSH"); told = true; }
        Sleep(2000);
    }
    throw ToolError("macOS didn't accept SSH within 10 minutes. Check the runtime tool's status and log actions.");
}

ProcResult guest(const std::string& script, const GuestOptions& o) {
    ensure_runtime(o.ctx);
    note_activity();
    std::string body = script;
    std::string token;
    if (o.killable) {
        token = unique_token("r");
        body = "mkdir -p ~/.wsm-mcp/run; echo $$ > ~/.wsm-mcp/run/" + token + "; trap 'rm -f ~/.wsm-mcp/run/" + token +
               "' EXIT\n" + script;
    }
    std::string stdin_data = o.stdin_data;
    std::string remote;
    if (body.size() > 24000) {
        if (!stdin_data.empty() || o.stdin_file) throw ToolError("The command is too long to send together with input data.");
        remote = o.login ? "exec zsh -l -s" : "exec zsh -s";
        stdin_data = body;
    } else {
        remote = o.login ? "exec zsh -lc " + q(body) : body;
    }
    ProcOptions po;
    po.stdin_data = stdin_data;
    po.stdin_file = o.stdin_file;
    po.stdout_file = o.stdout_file;
    po.timeout_s = o.timeout_s;
    po.ctx = o.ctx;
    po.progress = o.progress;
    if (!token.empty()) {
        po.on_kill = [token] {
            // The SSH client is gone; end what it started in macOS.
            try {
                const Target t = target();
                ProcOptions k;
                k.timeout_s = 20;
                const std::string f = "~/.wsm-mcp/run/" + token;
                run_process(ssh_command(t, std::string(kShellKillTree) + "[ -f " + f + " ] && { p=$(cat " + f +
                                               "); for c in $(pgrep -P $p); do killtree $c TERM; done; sleep 2; "
                                               "for c in $(pgrep -P $p); do killtree $c KILL; done; kill -KILL $p 2>/dev/null; rm -f " + f + "; }"),
                            k);
            } catch (...) {
            }
        };
    }
    const Target t = target();
    ProcResult r = run_process(ssh_command(t, remote), po);
    if (!r.started) throw ToolError("Couldn't start ssh: " + r.start_error);
    if (ssh_connect_failure(r) && !o.stdin_file && !o.stdout_file) {
        // The runtime may have paused or restarted since the last check: once more.
        invalidate_ready();
        ensure_runtime(o.ctx);
        r = run_process(ssh_command(t, remote), po);
    }
    if (ssh_connect_failure(r)) {
        invalidate_ready();
        throw ToolError("Couldn't reach macOS over SSH: " + trim(r.err));
    }
    note_activity();
    return r;
}

std::string guest_ok(const std::string& script, const GuestOptions& o) {
    const ProcResult r = guest(script, o);
    if (r.timed_out) throw ToolError("Timed out after " + std::to_string(static_cast<int>(o.timeout_s)) + " s");
    if (r.cancelled) throw ToolError("Cancelled");
    if (r.exit_code != 0) {
        std::string msg = trim(r.err);
        if (msg.empty()) msg = trim(r.out);
        throw ToolError(msg.empty() ? "Failed (exit code " + std::to_string(r.exit_code) + ")" : clip(msg, 8000));
    }
    return r.out;
}

std::string jxa(const std::string& script, const Value& args, double timeout_s) {
    GuestOptions o;
    o.stdin_data = script;
    o.timeout_s = timeout_s;
    const std::string out = guest_ok("exec osascript -l JavaScript - " + q(args.dump()), o);
    return out;
}

Value jxa_json(const std::string& script, const Value& args, double timeout_s) {
    const std::string out = trim(jxa(script, args, timeout_s));
    Value v;
    if (!Value::parse(out, v)) throw ToolError("Unexpected reply from macOS: " + clip(out, 2000));
    if (v.is_object() && v.contains("error")) throw ToolError(v.get_string("error"));
    return v;
}

ToolResult process_result(const ProcResult& r, size_t max_chars, const std::string& extra) {
    std::ostringstream head;
    if (r.timed_out) head << "Timed out after " << static_cast<int>(r.seconds) << " s (the command was stopped).";
    else if (r.cancelled) head << "Cancelled after " << static_cast<int>(r.seconds) << " s.";
    else {
        char secs[32];
        std::snprintf(secs, sizeof(secs), "%.1f", r.seconds);
        head << "Exit code " << r.exit_code << " (" << secs << " s).";
    }
    if (!extra.empty()) head << " " << extra;
    std::string text = head.str();
    const std::string out = json::sanitize_utf8(r.out), err = json::sanitize_utf8(r.err);
    if (!out.empty()) text += "\n--- stdout ---\n" + clip(out, max_chars);
    if (!err.empty()) text += "\n--- stderr ---\n" + clip(err, std::max<size_t>(max_chars / 2, 2000));
    if (out.empty() && err.empty()) text += " (no output)";
    ToolResult res = ToolResult::text(text);
    res.is_error = r.timed_out || r.cancelled || r.exit_code != 0;
    res.structured = obj({{"exit_code", r.exit_code}, {"timed_out", r.timed_out}, {"cancelled", r.cancelled},
                          {"seconds", r.seconds}, {"stdout_bytes", static_cast<double>(r.out_bytes)},
                          {"stderr_bytes", static_cast<double>(r.err_bytes)}});
    return res;
}

std::wstring guest_ssh_command(const std::vector<std::string>& options, const std::string& remote) {
    const Target t = target();
    std::vector<std::string> args = {"-o", "ConnectTimeout=15"};
    for (const auto& o : options) args.push_back(o);
    for (auto& a : wsm::terminal::ssh_arguments(t.key, t.port, false, remote)) args.push_back(a);
    return command_line(t.ssh, args);
}

HANDLE spawn_background(const std::wstring& cmdline) {
    std::wstring cmd = cmdline;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (nul == INVALID_HANDLE_VALUE) return nullptr;
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<char> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size);
    UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &nul, sizeof(HANDLE), nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = nul;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                   EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr,
                                   &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    CloseHandle(nul);
    if (!ok) return nullptr;
    if (kill_job()) AssignProcessToJobObject(kill_job(), pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

// =====================================================================================
// QEMU monitor
// =====================================================================================

bool qmp_execute(const std::string& cmd, std::string& response, std::string& error) {
    wsm::core::QmpUnixClient qmp;
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (qmp.execute(cmd, response, 5000)) {
            if (response.find("\"error\"") != std::string::npos) {
                Value v;
                if (Value::parse(response, v)) error = v["error"].get_string("desc", response);
                else error = response;
                return false;
            }
            return true;
        }
        Sleep(150 + attempt * 100);
    }
    error = "The runtime's QEMU monitor didn't answer (is the runtime running?)";
    return false;
}

// =====================================================================================
// keep-awake: WSM pauses an idle runtime (no app windows, no SSH session) after a few
// minutes. While an agent is working, or its background jobs run, an idle SSH session
// keeps it awake.
// =====================================================================================

namespace {
std::atomic<int> g_keep_awake_mode{0};   // 0 auto, 1 always, -1 never
std::mutex g_jobs_mu;
std::set<std::string> g_jobs_watch;      // jobs this server started that may still run

void keep_awake_loop() {
    HANDLE session = nullptr;
    ULONGLONG last_job_check = 0;
    for (;;) {
        Sleep(15000);
        bool want = false;
        const int mode = g_keep_awake_mode.load();
        const ULONGLONG now = GetTickCount64();
        if (mode > 0) want = true;
        else if (mode == 0) {
            if (now - g_last_activity.load() < 10ull * 60 * 1000 && g_last_activity.load() != 0) want = true;
            std::set<std::string> jobs;
            { std::lock_guard<std::mutex> l(g_jobs_mu); jobs = g_jobs_watch; }
            if (!jobs.empty()) {
                want = true;
                if (now - last_job_check > 60000 && daemon_state() == "ready") {
                    last_job_check = now;
                    std::string ids;
                    for (const auto& j : jobs) ids += " " + q(j);
                    try {
                        const Target t = target();
                        ProcOptions po;
                        po.timeout_s = 30;
                        const ProcResult r = run_process(
                            ssh_command(t, "for j in" + ids + "; do D=~/.wsm-mcp/jobs/$j; { [ ! -d $D ] || [ -f $D/exit ] || "
                                           "! kill -0 $(cat $D/pid 2>/dev/null) 2>/dev/null; } && echo $j; done"),
                            po);
                        if (r.exit_code == 0) {
                            std::lock_guard<std::mutex> l(g_jobs_mu);
                            for (const auto& j : split_lines(r.out)) g_jobs_watch.erase(trim(j));
                        }
                    } catch (...) {
                    }
                }
            }
        }
        const bool alive = session && WaitForSingleObject(session, 0) == WAIT_TIMEOUT;
        if (want && !alive) {
            if (session) { CloseHandle(session); session = nullptr; }
            if (daemon_state() != "ready") continue;
            try {
                session = spawn_background(ssh_command(target(), "exec sleep 86400"));
            } catch (...) {
            }
        } else if (!want && alive) {
            TerminateProcess(session, 0);
            CloseHandle(session);
            session = nullptr;
        }
    }
}
} // namespace

// =====================================================================================
// tools: runtime
// =====================================================================================

static Value parse_or_text(const std::string& body) {
    Value v;
    if (Value::parse(body, v)) return v;
    return Value(body);
}

static ToolResult tool_runtime(const Value& a, CallContext& ctx) {
    const std::string action = a.get_string("action", "status");
    if (!wsm::daemon::ensure_service()) throw ToolError("Couldn't start the WSM service (wsmd.exe next to wsm.exe).");
    auto status = [] {
        std::string body;
        daemon_state(&body);
        Value v = parse_or_text(body);
        if (v.is_object()) {
            v.set("portable_mode", wsm::core::portable_mode());
            v.set("wsm_root", wsm_root());
            v.set("wsm_version", wsm::kWsmVersion);
        }
        return v;
    };
    if (action == "status") {
        Value v = status();
        return result_with(json_text(v), v);
    }
    if (action == "start") {
        invalidate_ready();
        ensure_runtime(&ctx);
        Value v = status();
        return result_with("The macOS runtime is running and answers SSH.\n" + json_text(v), v);
    }
    if (action == "stop" || action == "restart") {
        invalidate_ready();
        auto r = wsm::daemon::post("/api/vm/stop", {}, 180000);
        if (!r.reached) throw ToolError("The WSM service didn't answer.");
        if (action == "stop") return ToolResult::text("Stop requested: " + r.body);
        Sleep(3000);
        ensure_runtime(&ctx);
        return ToolResult::text("The macOS runtime restarted and answers SSH.");
    }
    if (action == "sleep") {
        invalidate_ready();
        auto r = wsm::daemon::post("/api/vm/sleep", {}, 60000);
        return ToolResult::text("Pause requested: " + r.body);
    }
    if (action == "log") {
        auto r = wsm::daemon::get("/api/vm/log", 15000);
        Value v = parse_or_text(r.body);
        return ToolResult::text(v.is_object() ? v.get_string("log") : r.body);
    }
    if (action == "setup_plan") {
        auto r = wsm::daemon::get("/api/setup/plan", 180000);
        return result_with(json_text(parse_or_text(r.body)), parse_or_text(r.body));
    }
    if (action == "setup_progress") {
        auto r = wsm::daemon::get("/api/setup/progress", 15000);
        return result_with(json_text(parse_or_text(r.body)), parse_or_text(r.body));
    }
    if (action == "setup") {
        if (!a.get_bool("license_accepted"))
            throw ToolError("Setup downloads macOS from Apple and installs it in the runtime. macOS is licensed by Apple "
                            "(https://www.apple.com/legal/sla/). Ask the user to read and accept it, then call again with "
                            "license_accepted=true.");
        Value progress = parse_or_text(wsm::daemon::get("/api/setup/progress").body);
        const std::string state = daemon_state();
        const auto next = wsm::terminal::setup_action(progress.get_bool("busy"),
                                                      !state.empty() && state != "not_installed", setup_finished());
        if (next == wsm::terminal::SetupAction::AlreadyInstalled)
            return ToolResult::text("The macOS runtime is already installed (state: " + state + ").");
        if (next != wsm::terminal::SetupAction::Follow) {
            // Begin also continues an unfinished install on the existing disk.
            auto r = wsm::daemon::post("/api/setup/begin", "{\"license_accepted\":true}", 120000);
            Value v = parse_or_text(r.body);
            if (!v.get_bool("ok")) throw ToolError("Setup didn't start: " + v.get_string("error", r.body));
        }
        if (!a.get_bool("wait", false))
            return ToolResult::text("Setup is running (typically 40-60 minutes). Follow it with action=setup_progress, "
                                    "or call action=setup with wait=true.");
        const double limit = std::clamp<double>(a.get_number("timeout_s", 3600), 10, 4 * 3600);
        const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(limit * 1000);
        std::string last;
        while (GetTickCount64() < deadline) {
            if (ctx.is_cancelled()) return ToolResult::text("Stopped following; setup continues in the WSM service.");
            Value p = parse_or_text(wsm::daemon::get("/api/setup/progress").body);
            const std::string line = "[" + std::to_string(p.get_int("percent")) + "%] " + p.get_string("title") +
                                     (p.get_string("detail").empty() ? "" : " - " + p.get_string("detail"));
            if (line != last) { ctx.report(line); last = line; }
            const std::string st = p.get_string("state");
            if (st == "ready") return ToolResult::text("macOS is installed and ready.");
            if (st == "failed") throw ToolError("Setup failed: " + p.get_string("error"));
            if (st == "idle" && !p.get_bool("busy")) throw ToolError("Setup stopped. Last progress: " + last);
            Sleep(3000);
        }
        return ToolResult::text("Setup is still running (" + last + "). Check again with action=setup_progress.");
    }
    if (action == "resources") {
        if (a.contains("cpus") || a.contains("memory_mb")) {
            Value cur = parse_or_text(wsm::daemon::get("/api/settings/resources").body);
            const long long cpus = a.get_int("cpus", cur.get_int("cpus", 4));
            const long long mib = a.get_int("memory_mb", cur.get_int("memory_mib", 5120));
            auto r = wsm::daemon::post("/api/settings/resources", std::to_string(cpus) + " " + std::to_string(mib));
            Value v = parse_or_text(r.body);
            if (!v.get_bool("ok")) throw ToolError(v.get_string("error", r.body));
            return ToolResult::text(std::string("Resources set to ") + std::to_string(cpus) + " CPUs, " + std::to_string(mib) +
                                    " MB." + (v.get_bool("restart_needed") ? " They apply when the runtime restarts (action=restart)." : ""));
        }
        Value v = parse_or_text(wsm::daemon::get("/api/settings/resources").body);
        return result_with(json_text(v), v);
    }
    if (action == "keep_awake") {
        const std::string mode = a.get_string("mode", "auto");
        g_keep_awake_mode = mode == "on" ? 1 : mode == "off" ? -1 : 0;
        return ToolResult::text("Keep-awake: " + mode + ". (auto: kept awake while tools are used and for 10 minutes after, "
                                "and while background jobs started here run.)");
    }
    throw ToolError("Unknown action: " + action);
}

static ToolResult tool_daemon_api(const Value& a, CallContext&) {
    const std::string method = a.get_string("method", "GET");
    const std::string path = a.get_string("path");
    if (path.rfind("/api/", 0) != 0) throw ToolError("path must start with /api/");
    std::string body;
    if (a["body"].is_string()) body = a["body"].str();
    else if (!a["body"].is_null()) body = a["body"].dump();
    if (!wsm::daemon::ensure_service()) throw ToolError("Couldn't start the WSM service.");
    const DWORD timeout = static_cast<DWORD>(std::clamp<double>(a.get_number("timeout_s", 60), 1, 3600) * 1000);
    auto r = wsm::daemon::request(method == "POST" ? "POST" : "GET", path, body, timeout);
    if (!r.reached) throw ToolError("The WSM service didn't answer.");
    Value v = parse_or_text(r.body);
    std::string text = "HTTP " + std::to_string(r.status) + "\n";
    text += v.is_string() ? clip(v.str(), 50000) : json_text(v);
    ToolResult res = ToolResult::text(text);
    res.is_error = r.status >= 400;
    return res;
}

// =====================================================================================
// tools: commands and jobs
// =====================================================================================

static std::string env_exports(const Value& env) {
    std::string s;
    if (!env.is_object()) return s;
    for (size_t i = 0; i < env.keys().size(); ++i) {
        const std::string& k = env.keys()[i];
        bool ok = !k.empty() && !std::isdigit(static_cast<unsigned char>(k[0]));
        for (char c : k) if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') ok = false;
        if (!ok) throw ToolError("Invalid environment variable name: " + k);
        s += "export " + k + "=" + q(env.value_at(i).as_string()) + "\n";
    }
    return s;
}

static std::string shell_of(const Value& a) {
    const std::string sh = a.get_string("shell", "zsh");
    if (sh != "zsh" && sh != "bash" && sh != "sh") throw ToolError("shell must be zsh, bash or sh");
    return "/bin/" + sh;
}

// cd + exports + the command, run by the chosen shell (optionally as root).
static std::string command_script(const Value& a, const std::string& command) {
    std::string s;
    const std::string cwd = a.get_string("cwd");
    if (!cwd.empty()) s += "cd " + gpath(cwd) + " || exit 1\n";
    s += env_exports(a["env"]);
    s += std::string(a.get_bool("sudo") ? "sudo -n -E " : "") + shell_of(a) + " -c " + q(command);
    return s;
}

static ToolResult tool_shell(const Value& a, CallContext& ctx) {
    GuestOptions o;
    o.login = a.get_bool("login", true);
    o.killable = true;
    o.ctx = &ctx;
    o.progress = true;
    o.timeout_s = std::clamp<double>(a.get_number("timeout_s", 600), 1, 6 * 3600);
    o.stdin_data = a.get_string("stdin");
    const ProcResult r = guest(command_script(a, a.get_string("command")), o);
    return process_result(r, static_cast<size_t>(std::clamp<long long>(a.get_int("max_output_chars", 30000), 1000, 2000000)));
}

static std::string job_dir(const std::string& id) {
    for (char c : id)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') throw ToolError("Invalid job id: " + id);
    return "\"$HOME/.wsm-mcp/jobs/" + id + "\"";
}

static Value job_snapshot(const std::string& id, long long offset, long long max_chars, CallContext* ctx) {
    const std::string D = job_dir(id);
    const std::string script =
        "D=" + D + "; [ -d \"$D\" ] || { echo 'No such job: " + id + "' >&2; exit 3; }\n"
        "size=$(stat -f %z \"$D/output.log\" 2>/dev/null || echo 0)\n"
        "if [ -f \"$D/exit\" ]; then st=\"exited $(cat \"$D/exit\")\"; elif kill -0 $(cat \"$D/pid\" 2>/dev/null) 2>/dev/null; then st=running; else st=lost; fi\n"
        "max=" + std::to_string(max_chars) + "\n" +
        (offset >= 0 ? "off=" + std::to_string(offset) + "\n" : "off=$(( size > max ? size - max : 0 ))\n") +
        "echo \"$st\"; echo \"$size\"; echo \"$off\"; cat \"$D/name\" 2>/dev/null; echo\n"
        "tail -c +$((off+1)) \"$D/output.log\" 2>/dev/null | head -c $max\n";
    GuestOptions o;
    o.ctx = ctx;
    o.timeout_s = 60;
    const std::string out = guest_ok(script, o);
    // status \n size \n offset \n name \n data
    size_t p = 0;
    auto next = [&] {
        const auto nl = out.find('\n', p);
        std::string line = out.substr(p, nl == std::string::npos ? std::string::npos : nl - p);
        p = nl == std::string::npos ? out.size() : nl + 1;
        return line;
    };
    const std::string st = next();
    const long long size = std::atoll(next().c_str());
    const long long off = std::atoll(next().c_str());
    const std::string name = next();
    const std::string data = out.substr(p);
    Value v = obj({{"id", id}, {"name", name}, {"state", st.rfind("exited", 0) == 0 ? "exited" : st},
                   {"output_size", static_cast<double>(size)}, {"offset", static_cast<double>(off)},
                   {"next_offset", static_cast<double>(off + static_cast<long long>(data.size()))}});
    if (st.rfind("exited ", 0) == 0) v.set("exit_code", std::atoi(st.c_str() + 7));
    v.set("output", json::sanitize_utf8(data));
    return v;
}

// Job output as an agent wants to read it. strip_cr: a line redrawn with \r (progress bars,
// download counters) keeps only what was drawn last. tail_lines: only the last N lines.
static std::string shape_job_output(const std::string& raw, bool strip_cr, long long tail_lines, long long& dropped) {
    dropped = 0;
    std::string out;
    if (strip_cr) {
        out.reserve(raw.size());
        size_t start = 0;
        while (start < raw.size()) {
            size_t nl = raw.find('\n', start);
            const size_t end = nl == std::string::npos ? raw.size() : nl;
            size_t from = start;
            // "\r\n" is an ordinary line end; any other \r restarts the line.
            size_t last = end;
            for (size_t i = end; i > start; --i) {
                if (raw[i - 1] == '\r' && i != end) { last = i; break; }
            }
            if (last != end) from = last;
            std::string line = raw.substr(from, end - from);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            out += line;
            if (nl != std::string::npos) out += '\n';
            start = end + 1;
        }
    } else {
        out = raw;
    }
    if (tail_lines > 0) {
        size_t pos = out.size();
        if (pos && out[pos - 1] == '\n') --pos;
        long long n = 0;
        while (pos > 0) {
            const size_t nl = out.rfind('\n', pos - 1);
            if (nl == std::string::npos) { pos = 0; break; }
            if (++n >= tail_lines) { pos = nl + 1; break; }
            pos = nl;
        }
        if (pos > 0) {
            dropped = static_cast<long long>(std::count(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(pos), '\n'));
            out = out.substr(pos);
        }
    }
    return out;
}

static ToolResult job_result(const Value& v, const std::string& lead = {}, const Value& opts = Value()) {
    std::string text = lead.empty() ? "" : lead + "\n";
    text += "Job " + v.get_string("id") + (v.get_string("name").empty() ? "" : " (" + v.get_string("name") + ")") + ": " +
            v.get_string("state") + (v.contains("exit_code") ? " with exit code " + std::to_string(v.get_int("exit_code")) : "") +
            ". Output bytes " + std::to_string(v.get_int("offset")) + "-" + std::to_string(v.get_int("next_offset")) + " of " +
            std::to_string(v.get_int("output_size")) + " (pass offset=" + std::to_string(v.get_int("next_offset")) +
            " to continue).\n";
    long long dropped = 0;
    const std::string out = shape_job_output(v.get_string("output"), opts.get_bool("strip_cr", true),
                                             opts.get_int("tail_lines", 0), dropped);
    if (dropped > 0) text += "(" + std::to_string(dropped) + " earlier lines left out: tail_lines)\n";
    text += out.empty() ? "(no new output)" : out;
    Value s = v;
    s.set("output", out);
    // Always there, so a client can read it without parsing the text: null while running.
    s.set("running", v.get_string("state") == "running");
    if (!v.contains("exit_code")) s.set("exit_code", Value());
    if (!lead.empty()) s.set("note", lead);
    return result_with(text, s);
}

static ToolResult tool_job(const Value& a, CallContext& ctx) {
    const std::string action = a.get_string("action");
    const long long max_chars = std::clamp<long long>(a.get_int("max_chars", 20000), 100, 2000000);
    if (action == "start") {
        const std::string command = a.get_string("command");
        if (command.empty()) throw ToolError("command is required to start a job");
        const std::string id = unique_token("j");
        const std::string D = job_dir(id);
        std::string run = "D=" + D + "\n";
        const std::string cwd = a.get_string("cwd");
        if (!cwd.empty()) run += "cd " + gpath(cwd) + " || { echo \"wsm: cannot cd to " + cwd + "\" >> \"$D/output.log\"; echo 1 > \"$D/exit\"; exit 1; }\n";
        run += env_exports(a["env"]);
        run += std::string(a.get_bool("sudo") ? "sudo -n -E " : "") + shell_of(a) + " -c " + q(command) +
               " >> \"$D/output.log\" 2>&1 < /dev/null\n"
               "echo $? > \"$D/exit.tmp\" && mv \"$D/exit.tmp\" \"$D/exit\"\n";
        const std::string name = a.get_string("name");
        // name, command, cwd, shell, sudo and started are what the Jobs views show (mcp_jobs.hpp).
        const std::string launch =
            "D=" + D + "; mkdir -p \"$D\" && cat > \"$D/run.sh\" && : > \"$D/output.log\"\n"
            "printf %s " + q(name) + " > \"$D/name\"; printf %s " + q(command.substr(0, 8000)) + " > \"$D/command\"\n"
            "printf %s " + q(cwd) + " > \"$D/cwd\"; printf %s " + q(a.get_string("shell", "zsh")) + " > \"$D/shell\"\n"
            "printf %s " + std::string(a.get_bool("sudo") ? "1" : "0") + " > \"$D/sudo\"; date +%s > \"$D/started\"\n"
            "cd \"$HOME\"; nohup /bin/zsh -l \"$D/run.sh\" > /dev/null 2>&1 < /dev/null &\n"
            "echo $! > \"$D/pid\"; echo ok\n";
        GuestOptions o;
        o.stdin_data = run;
        o.ctx = &ctx;
        o.timeout_s = 60;
        guest_ok(launch, o);
        { std::lock_guard<std::mutex> l(g_jobs_mu); g_jobs_watch.insert(id); }
        const double first_wait = std::clamp<double>(a.get_number("wait_s", 0), 0, 3600);
        if (first_wait > 0) {
            Value w = obj({{"action", "wait"}, {"id", id}, {"timeout_s", first_wait}, {"max_chars", max_chars}});
            if (a.contains("until_pattern")) w.set("until_pattern", a["until_pattern"]);
            for (const char* k : {"strip_cr", "tail_lines"})
                if (a.contains(k)) w.set(k, a[k]);
            return tool_job(w, ctx);
        }
        Sleep(800);
        return job_result(job_snapshot(id, 0, max_chars, &ctx), "Started job " + id + ".", a);
    }
    const std::string id = a.get_string("id");
    if (action == "status" || action == "output") {
        if (id.empty()) throw ToolError("id is required");
        return job_result(job_snapshot(id, a.contains("offset") ? a.get_int("offset") : -1, max_chars, &ctx), {}, a);
    }
    if (action == "wait") {
        if (id.empty()) throw ToolError("id is required");
        const double t = std::clamp<double>(a.get_number("timeout_s", 300), 1, 4 * 3600);
        const std::string pat = a.get_string("until_pattern");
        const long long since = a.get_int("offset", 0);
        const std::string D = job_dir(id);
        std::string script =
            "D=" + D + "; [ -d \"$D\" ] || { echo 'No such job: " + id + "' >&2; exit 3; }\n"
            "end=$(( $(date +%s) + " + std::to_string(static_cast<long long>(t)) + " ))\n"
            "while :; do\n"
            "  [ -f \"$D/exit\" ] && { echo EXITED; break; }\n";
        if (!pat.empty())
            script += "  tail -c +" + std::to_string(since + 1) + " \"$D/output.log\" | grep -qE -- " + q(pat) + " && { echo MATCHED; break; }\n";
        script +=
            "  kill -0 $(cat \"$D/pid\" 2>/dev/null) 2>/dev/null || { sleep 1; [ -f \"$D/exit\" ] && { echo EXITED; break; }; echo LOST; break; }\n"
            "  [ $(date +%s) -ge $end ] && { echo TIMEOUT; break; }\n"
            "  sleep 1\n"
            "done\n";
        GuestOptions o;
        o.ctx = &ctx;
        o.timeout_s = t + 60;
        o.killable = true;
        const ProcResult r = guest(script, o);
        if (r.cancelled) return ToolResult::text("Stopped waiting (the job keeps running).");
        if (r.exit_code == 3) throw ToolError(trim(r.err));
        const std::string why = trim(r.out);
        std::string lead = why == "MATCHED" ? "The output matched the pattern." :
                           why == "TIMEOUT" ? "Still running after " + std::to_string(static_cast<long long>(t)) + " s." :
                           why == "LOST" ? "The job's process is gone without an exit code (macOS restarted?)." : "The job finished.";
        ToolResult res = job_result(job_snapshot(id, -1, max_chars, &ctx), lead, a);
        res.structured.set("reason", why == "MATCHED" ? "matched" : why == "TIMEOUT" ? "timeout" : why == "LOST" ? "lost" : "exited");
        return res;
    }
    if (action == "stop") {
        if (id.empty()) throw ToolError("id is required");
        std::string sig = a.get_string("signal", "TERM");
        for (auto& c : sig) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (sig.rfind("SIG", 0) == 0) sig = sig.substr(3);
        if (sig != "TERM" && sig != "INT" && sig != "KILL" && sig != "HUP" && sig != "QUIT" && sig != "USR1" && sig != "USR2")
            throw ToolError("signal must be TERM, INT, KILL, HUP, QUIT, USR1 or USR2");
        const std::string D = job_dir(id);
        const std::string script = std::string(kShellKillTree) +
            "D=" + D + "; [ -d \"$D\" ] || { echo 'No such job: " + id + "' >&2; exit 3; }\n"
            "p=$(cat \"$D/pid\" 2>/dev/null); [ -f \"$D/exit\" ] && { echo already; exit 0; }\n"
            "for c in $(pgrep -P $p); do killtree $c " + sig + "; done\n"
            "for i in 1 2 3 4 5 6 7 8 9 10; do [ -f \"$D/exit\" ] && break; sleep 0.5; done\n" +
            (sig == "KILL" || !a.get_bool("force", true) ? std::string() :
             "[ -f \"$D/exit\" ] || { for c in $(pgrep -P $p); do killtree $c KILL; done; sleep 1; }\n") +
            "echo stopped\n";
        GuestOptions o;
        o.ctx = &ctx;
        guest_ok(script, o);
        return job_result(job_snapshot(id, -1, std::min<long long>(max_chars, 4000), &ctx), "Signal sent.", a);
    }
    if (action == "list") {
        const std::string script =
            "cd ~/.wsm-mcp/jobs 2>/dev/null || exit 0\n"
            "for j in $(ls -t); do D=$j; [ -d \"$D\" ] || continue\n"
            "  if [ -f $D/exit ]; then st=\"exited $(cat $D/exit)\"; elif kill -0 $(cat $D/pid 2>/dev/null) 2>/dev/null; then st=running; else st=lost; fi\n"
            "  printf '%s\\t%s\\t%s\\t%s\\t%s\\n' \"$j\" \"$st\" \"$(cat $D/started 2>/dev/null)\" \"$(cat $D/name 2>/dev/null | tr '\\t\\n' '  ')\" \"$(head -c 160 $D/command 2>/dev/null | tr '\\t\\n' '  ')\"\n"
            "done\n";
        GuestOptions o;
        o.ctx = &ctx;
        const std::string out = guest_ok(script, o);
        Value list = Value::array();
        std::string text;
        for (const auto& line : split_lines(out)) {
            std::vector<std::string> f;
            std::string cur;
            for (char c : line) { if (c == '\t') { f.push_back(cur); cur.clear(); } else cur += c; }
            f.push_back(cur);
            if (f.size() < 5) continue;
            list.push(obj({{"id", f[0]}, {"state", f[1]}, {"started", std::atoll(f[2].c_str())}, {"name", f[3]}, {"command", f[4]}}));
            text += f[0] + "  " + f[1] + "  " + (f[3].empty() ? "" : "[" + f[3] + "] ") + f[4] + "\n";
        }
        return result_with(text.empty() ? "No jobs." : text, obj({{"jobs", list}}));
    }
    if (action == "remove") {
        std::string script;
        if (id.empty() || id == "finished") {
            script = "cd ~/.wsm-mcp/jobs 2>/dev/null || exit 0; n=0; for j in *; do [ -f $j/exit ] || "
                     "! kill -0 $(cat $j/pid 2>/dev/null) 2>/dev/null || continue; rm -rf -- \"$j\"; n=$((n+1)); done; echo \"removed $n\"";
        } else {
            const std::string D = job_dir(id);
            script = "D=" + D + "; [ -f \"$D/exit\" ] || ! kill -0 $(cat \"$D/pid\" 2>/dev/null) 2>/dev/null || "
                     "{ echo 'The job is still running; stop it first.' >&2; exit 1; }; rm -rf \"$D\"; echo removed";
        }
        GuestOptions o;
        o.ctx = &ctx;
        return ToolResult::text(trim(guest_ok(script, o)));
    }
    throw ToolError("Unknown action: " + action);
}

ToolResult run_job_tool(const Value& args, CallContext& ctx) { return tool_job(args, ctx); }

// Windows commands (the host): PowerShell, pwsh or cmd.
static ToolResult tool_host_shell(const Value& a, CallContext& ctx) {
    const std::string sh = a.get_string("shell", "powershell");
    const std::string command = a.get_string("command");
    std::wstring cmdline;
    if (sh == "powershell" || sh == "pwsh") {
        const std::string script = "[Console]::OutputEncoding = [Text.Encoding]::UTF8; $OutputEncoding = [Text.Encoding]::UTF8; "
                                   "$ProgressPreference = 'SilentlyContinue'\n" + command;
        const std::wstring w = widen(script);
        std::string utf16(reinterpret_cast<const char*>(w.data()), w.size() * sizeof(wchar_t));
        cmdline = (sh == "pwsh" ? L"pwsh.exe" : L"powershell.exe") +
                  std::wstring(L" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand ") +
                  widen(image::base64_encode(utf16));
    } else if (sh == "cmd") {
        cmdline = L"cmd.exe /d /s /c \"chcp 65001 >nul & " + widen(command) + L"\"";
    } else {
        throw ToolError("shell must be powershell, pwsh or cmd");
    }
    ProcOptions o;
    o.ctx = &ctx;
    o.progress = true;
    o.timeout_s = std::clamp<double>(a.get_number("timeout_s", 300), 1, 6 * 3600);
    o.stdin_data = a.get_string("stdin");
    const std::string cwd = a.get_string("cwd");
    if (!cwd.empty()) o.cwd = widen(cwd);
    const Value& env = a["env"];
    if (env.is_object() && env.size()) {
        std::map<std::wstring, std::wstring> vars;
        if (wchar_t* block = GetEnvironmentStringsW()) {
            for (const wchar_t* p = block; *p; p += wcslen(p) + 1) {
                const std::wstring e = p;
                const auto eq = e.find(L'=', 1);
                if (eq != std::wstring::npos) vars[e.substr(0, eq)] = e.substr(eq + 1);
            }
            FreeEnvironmentStringsW(block);
        }
        for (size_t i = 0; i < env.keys().size(); ++i) vars[widen(env.keys()[i])] = widen(env.value_at(i).as_string());
        for (const auto& kv : vars) { o.environment += kv.first + L"=" + kv.second; o.environment.push_back(L'\0'); }
        o.environment.push_back(L'\0');
    }
    const ProcResult r = run_process(cmdline, o);
    if (!r.started) throw ToolError(r.start_error);
    return process_result(r, static_cast<size_t>(std::clamp<long long>(a.get_int("max_output_chars", 30000), 1000, 2000000)));
}

// =====================================================================================
// tools: files
// =====================================================================================

static bool looks_binary(const std::string& s) {
    if (s.find('\0') != std::string::npos) return true;
    return json::sanitize_utf8(s) != s;
}

static std::string ext_of(const std::string& path) {
    const auto dot = path.find_last_of('.');
    const auto slash = path.find_last_of("/\\");
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return {};
    std::string e = path.substr(dot + 1);
    for (auto& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return e;
}

static ToolResult tool_file_read(const Value& a, CallContext& ctx) {
    const std::string path = a.get_string("path");
    const std::string f = gpath(path);
    const long long max_bytes = std::clamp<long long>(a.get_int("max_bytes", 256 * 1024), 1, 64ll << 20);
    std::string reader;
    const long long start_line = a.get_int("start_line", 0);
    if (start_line > 0) {
        const long long count = a.get_int("line_count", 0);
        reader = "sed -n '" + std::to_string(start_line) + "," + (count > 0 ? std::to_string(start_line + count - 1) : std::string("$")) +
                 "p' \"$f\" | head -c " + std::to_string(max_bytes);
    } else {
        const long long off = std::max<long long>(0, a.get_int("offset", 0));
        const long long len = a.contains("length") ? std::clamp<long long>(a.get_int("length"), 0, 64ll << 20) : max_bytes;
        reader = "tail -c +" + std::to_string(off + 1) + " \"$f\" | head -c " + std::to_string(len);
    }
    const std::string script =
        "f=" + f + "\n"
        "[ -e \"$f\" ] || { echo \"No such file: $f\" >&2; exit 2; }\n"
        "[ -d \"$f\" ] && { echo \"$f is a directory (use file_list)\" >&2; exit 2; }\n"
        "stat -f %z \"$f\"; " + reader + " | base64\n";
    GuestOptions o;
    o.ctx = &ctx;
    o.timeout_s = 300;
    const std::string out = guest_ok(script, o);
    const auto nl = out.find('\n');
    const long long size = std::atoll(out.substr(0, nl).c_str());
    std::string data;
    image::base64_decode(nl == std::string::npos ? std::string() : out.substr(nl + 1), data);

    const std::string enc = a.get_string("encoding", "auto");
    const std::string ext = ext_of(path);
    const bool image_ext = ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "gif" || ext == "bmp" || ext == "tiff" || ext == "heic";
    if ((enc == "auto" && image_ext) || enc == "image") {
        image::Image img;
        std::string err;
        if (image::decode(data, img, err)) {
            int w = 0, h = 0;
            const int maxw = static_cast<int>(a.get_int("max_width", 1568));
            image::fit(img.width, img.height, maxw, maxw, w, h);
            const image::Image scaled = image::scale(img, w, h);
            return image_tool_result(scaled, "png", 90, path + " (" + std::to_string(img.width) + "x" + std::to_string(img.height) + " image)",
                                     obj({{"width", img.width}, {"height", img.height}, {"size", static_cast<double>(size)}}));
        }
        if (enc == "image") throw ToolError("Not a readable image: " + err);
    }
    if (enc == "base64" || (enc == "auto" && looks_binary(data))) {
        return result_with(path + ": " + std::to_string(size) + " bytes, binary; " + std::to_string(data.size()) +
                           " bytes shown as base64:\n" + image::base64_encode(data),
                           obj({{"size", static_cast<double>(size)}, {"encoding", "base64"}, {"bytes", static_cast<double>(data.size())}}));
    }
    std::string text = json::sanitize_utf8(data);
    if (a.get_bool("line_numbers", false)) {
        std::string numbered;
        long long n = start_line > 0 ? start_line : 1;
        size_t p = 0;
        while (p < text.size()) {
            const auto e = text.find('\n', p);
            char num[24];
            std::snprintf(num, sizeof(num), "%6lld\t", n++);
            numbered += num;
            numbered += text.substr(p, e == std::string::npos ? std::string::npos : e - p + 1);
            if (e == std::string::npos) break;
            p = e + 1;
        }
        text = numbered;
    }
    const bool partial = static_cast<long long>(data.size()) < size;
    std::string head = partial ? "[" + path + ": showing " + std::to_string(data.size()) + " of " + std::to_string(size) +
                                     " bytes; use offset/length or start_line/line_count for more]\n"
                               : "";
    return result_with(head + text, obj({{"size", static_cast<double>(size)}, {"bytes", static_cast<double>(data.size())},
                                         {"truncated", partial}}));
}

static ToolResult tool_file_write(const Value& a, CallContext& ctx) {
    const std::string path = a.get_string("path");
    std::string data;
    if (a.contains("content_base64")) {
        if (!image::base64_decode(a.get_string("content_base64"), data)) throw ToolError("content_base64 isn't valid base64");
    } else {
        data = a.get_string("content");
    }
    const std::string mode = a.get_string("mode");
    for (char c : mode) if (c < '0' || c > '7') throw ToolError("mode must be octal, like 644 or 755");
    std::string script = "f=" + gpath(path) + "\n";
    if (a.get_bool("create_dirs", true)) script += "mkdir -p \"$(dirname \"$f\")\" || exit 1\n";
    script += std::string("cat ") + (a.get_bool("append") ? ">>" : ">") + " \"$f\" || exit 1\n";
    if (!mode.empty()) script += "chmod " + mode + " \"$f\" || exit 1\n";
    script += "stat -f %z \"$f\"\n";
    GuestOptions o;
    o.ctx = &ctx;
    o.timeout_s = 300;
    o.stdin_data = data;
    const std::string out = guest_ok(script, o);
    return ToolResult::text("Wrote " + std::to_string(data.size()) + " bytes to " + path + " (now " + trim(out) + " bytes).");
}

static ToolResult tool_file_edit(const Value& a, CallContext& ctx) {
    const std::string path = a.get_string("path");
    std::vector<Value> edits;
    if (a["edits"].is_array()) edits = a["edits"].items();
    else edits.push_back(obj({{"old_string", a["old_string"]}, {"new_string", a["new_string"]}, {"replace_all", a.get_bool("replace_all")}}));
    if (edits.empty()) throw ToolError("No edits given");
    const std::string f = gpath(path);
    GuestOptions o;
    o.ctx = &ctx;
    o.timeout_s = 120;
    const std::string b64 = guest_ok("f=" + f + "; [ -f \"$f\" ] || { echo \"No such file: $f\" >&2; exit 2; }; base64 < \"$f\"", o);
    std::string text;
    image::base64_decode(b64, text);
    int total = 0;
    for (size_t i = 0; i < edits.size(); ++i) {
        const std::string from = edits[i].get_string("old_string");
        const std::string to = edits[i].get_string("new_string");
        const bool all = edits[i].get_bool("replace_all");
        if (from.empty()) throw ToolError("Edit " + std::to_string(i + 1) + ": old_string is empty");
        size_t count = 0;
        for (size_t p = text.find(from); p != std::string::npos; p = text.find(from, p + from.size())) ++count;
        if (count == 0) throw ToolError("Edit " + std::to_string(i + 1) + ": old_string not found in " + path + " (no changes made)");
        if (count > 1 && !all)
            throw ToolError("Edit " + std::to_string(i + 1) + ": old_string occurs " + std::to_string(count) +
                            " times; add more context or set replace_all (no changes made)");
        std::string out;
        size_t p = 0;
        for (size_t hit = text.find(from); hit != std::string::npos; hit = text.find(from, hit + from.size())) {
            out.append(text, p, hit - p);
            out += to;
            p = hit + from.size();
            if (!all) break;
        }
        out.append(text, p, std::string::npos);
        text = std::move(out);
        total += static_cast<int>(all ? count : 1);
    }
    GuestOptions w;
    w.ctx = &ctx;
    w.timeout_s = 120;
    w.stdin_data = text;
    guest_ok("f=" + f + "; cat > \"$f\"", w);
    return ToolResult::text("Edited " + path + ": " + std::to_string(total) + " replacement(s).");
}

static ToolResult tool_file_list(const Value& a, CallContext& ctx) {
    const std::string path = a.get_string("path", "~");
    const long long depth = std::clamp<long long>(a.get_int("depth", 1), 1, 50);
    const long long max_entries = std::clamp<long long>(a.get_int("max_entries", 500), 1, 20000);
    const std::string type = a.get_string("type", "any");
    std::string filters;
    if (!a.get_string("pattern").empty()) filters += " -name " + q(a.get_string("pattern"));
    if (type == "file") filters += " -type f";
    else if (type == "dir") filters += " -type d";
    const std::string fmt = "'%HT\t%z\t%Sm\t%N'";
    std::string find = "find . -mindepth 1 -maxdepth " + std::to_string(depth);
    if (!a.get_bool("include_hidden")) find += " -name '.*' -prune -o";
    if (!filters.empty()) find += " \\(" + filters + " \\)";
    find += " -exec stat -t '%Y-%m-%d %H:%M' -f " + fmt + " {} + 2>/dev/null";
    const std::string script =
        "d=" + gpath(path) + "\n"
        "[ -e \"$d\" ] || { echo \"No such file or directory: $d\" >&2; exit 2; }\n"
        "if [ ! -d \"$d\" ]; then stat -t '%Y-%m-%d %H:%M' -f " + fmt + " \"$d\"; exit 0; fi\n"
        "cd \"$d\" && echo \"$PWD\" && " + find + " | sort -t \"$(printf '\\t')\" -k4 | head -n " + std::to_string(max_entries + 1) + "\n";
    GuestOptions o;
    o.ctx = &ctx;
    o.timeout_s = 180;
    const std::string out = guest_ok(script, o);
    auto lines = split_lines(out);
    std::string base;
    if (!lines.empty() && lines[0].find('\t') == std::string::npos) { base = lines[0]; lines.erase(lines.begin()); }
    const bool more = static_cast<long long>(lines.size()) > max_entries;
    if (more) lines.resize(static_cast<size_t>(max_entries));
    Value entries = Value::array();
    std::string text = base.empty() ? "" : base + ":\n";
    for (const auto& l : lines) {
        std::vector<std::string> f;
        std::string cur;
        for (char c : l) { if (c == '\t' && f.size() < 3) { f.push_back(cur); cur.clear(); } else cur += c; }
        f.push_back(cur);
        if (f.size() < 4) continue;
        std::string name = f[3].rfind("./", 0) == 0 ? f[3].substr(2) : f[3];
        const std::string t = f[0] == "Directory" ? "dir" : f[0] == "Symbolic Link" ? "link" : f[0] == "Regular File" ? "file" : f[0];
        entries.push(obj({{"name", name}, {"type", t}, {"size", std::atof(f[1].c_str())}, {"modified", f[2]}}));
        char size[24];
        if (t == "dir") std::snprintf(size, sizeof(size), "%10s", "-");
        else std::snprintf(size, sizeof(size), "%10s", f[1].c_str());
        text += (t == "dir" ? "d " : t == "link" ? "l " : "- ") + std::string(size) + "  " + f[2] + "  " + name + (t == "dir" ? "/" : "") + "\n";
    }
    if (entries.size() == 0) text += "(empty)\n";
    if (more) text += "... more entries (raise max_entries or narrow with pattern/depth)\n";
    return result_with(text, obj({{"path", base}, {"entries", entries}, {"truncated", more}}));
}

static ToolResult tool_file_search(const Value& a, CallContext& ctx) {
    const std::string pattern = a.get_string("pattern");
    const std::string path = a.get_string("path", "~");
    const long long max_results = std::clamp<long long>(a.get_int("max_results", 200), 1, 10000);
    std::string cmd = "grep -rnI";
    if (a.get_bool("fixed_strings")) cmd += "F"; else cmd += "E";
    if (a.get_bool("ignore_case")) cmd += "i";
    if (a.get_bool("files_only")) cmd += "l";
    const long long context = a.get_int("context", 0);
    if (context > 0 && !a.get_bool("files_only")) cmd += " -C " + std::to_string(std::min<long long>(context, 20));
    for (const auto& g : a.get_strings("include")) cmd += " --include=" + q(g);
    std::vector<std::string> excl = a.contains("exclude_dirs") ? a.get_strings("exclude_dirs")
                                                               : std::vector<std::string>{".git", "node_modules", "DerivedData", "build", "Pods", ".build", ".swiftpm"};
    for (const auto& d : excl) cmd += " --exclude-dir=" + q(d);
    cmd += " -e " + q(pattern) + " -- " + gpath(path) + " 2>/dev/null | head -n " + std::to_string(max_results + 1);
    GuestOptions o;
    o.ctx = &ctx;
    o.timeout_s = std::clamp<double>(a.get_number("timeout_s", 120), 5, 1800);
    o.killable = true;
    const ProcResult r = guest(cmd, o);
    if (r.timed_out) throw ToolError("The search timed out; narrow path or include.");
    auto lines = split_lines(json::sanitize_utf8(r.out));
    if (lines.empty()) return ToolResult::text("No matches.");
    const bool more = static_cast<long long>(lines.size()) > max_results;
    if (more) lines.resize(static_cast<size_t>(max_results));
    std::string text;
    for (const auto& l : lines) text += l + "\n";
    if (more) text += "... more matches (raise max_results or narrow the search)\n";
    return ToolResult::text(text);
}

static ToolResult tool_file_ops(const Value& a, CallContext& ctx) {
    const std::string action = a.get_string("action");
    const std::string p = gpath(a.get_string("path"));
    const std::string dest_raw = a.get_string("destination");
    const std::string d = dest_raw.empty() ? std::string() : gpath(dest_raw);
    const bool overwrite = a.get_bool("overwrite", true);
    const std::string mode = a.get_string("mode");
    for (char c : mode) if (c < '0' || c > '7') throw ToolError("mode must be octal, like 755");
    auto need_dest = [&] { if (d.empty()) throw ToolError("destination is required for " + action); };
    std::string s = "p=" + p + "\n";
    if (action == "download") {
        // A URL straight into macOS (curl there), atomically, optionally checked against a sha256.
        const std::string url = a.get_string("url");
        if (url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0) throw ToolError("url (http:// or https://) is required");
        std::string sha;
        for (char c : a.get_string("sha256")) sha += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (!sha.empty() && (sha.size() != 64 || sha.find_first_not_of("0123456789abcdef") != std::string::npos))
            throw ToolError("sha256 must be 64 hex digits");
        std::string headers;
        const Value& h = a["headers"];
        for (size_t i = 0; h.is_object() && i < h.keys().size(); ++i) headers += " -H " + q(h.keys()[i] + ": " + h.value_at(i).as_string());
        const std::string raw = a.get_string("path");
        if (!raw.empty() && (raw.back() == '/' || raw.back() == '\\')) s += "mkdir -p \"$p\" || exit 1\n";
        s += "[ -d \"$p\" ] && p=\"${p%/}/$(basename \"$(printf %s " + q(url) + " | sed 's/[?#].*//')\")\"\n"
             "[ -e \"$p\" ] && [ " + std::string(overwrite ? "1" : "0") + " = 0 ] && { echo \"$p exists (overwrite=false)\" >&2; exit 1; }\n"
             "mkdir -p \"$(dirname \"$p\")\" || exit 1\n"
             "t=\"$p.wsm-part.$$\"\n"
             "curl -fL --retry 2 --connect-timeout 20 -sS" + headers + " -o \"$t\" " + q(url) + " || { rm -f \"$t\"; exit 1; }\n"
             "h=$(shasum -a 256 \"$t\" | cut -c1-64)\n"
             "[ -z " + q(sha) + " ] || [ \"$h\" = " + q(sha) + " ] || { rm -f \"$t\"; echo \"sha256 mismatch: got $h, expected " + sha + "\" >&2; exit 1; }\n" +
             (mode.empty() ? std::string() : "chmod " + mode + " \"$t\"\n") +
             "mv -f \"$t\" \"$p\" || exit 1\n"
             "echo \"saved $p\"; echo \"size: $(stat -f %z \"$p\") bytes\"; echo \"sha256: $h\"";
    } else if (action == "stat") {
        s += "[ -e \"$p\" ] || [ -L \"$p\" ] || { echo \"No such file: $p\" >&2; exit 2; }\n"
             "stat -f 'path: %N%ntype: %HT%nsize: %z bytes%nmode: %Sp (%Mp%Lp)%nowner: %Su:%Sg%nmodified: %Sm%ncreated: %SB%ninode: %i' \"$p\"\n"
             "[ -L \"$p\" ] && echo \"target: $(readlink \"$p\")\"; echo \"kind: $(file -b \"$p\" 2>/dev/null)\"\n"
             "x=$(xattr \"$p\" 2>/dev/null | tr '\\n' ' '); [ -n \"$x\" ] && echo \"xattrs: $x\"; true";
    } else if (action == "exists") {
        s += "if [ -d \"$p\" ]; then echo directory; elif [ -e \"$p\" ]; then echo file; elif [ -L \"$p\" ]; then echo broken-link; else echo missing; fi";
    } else if (action == "mkdir") {
        s += "mkdir -p" + (mode.empty() ? std::string() : " -m " + mode) + " \"$p\" && echo created";
    } else if (action == "delete") {
        s += "case \"$p\" in /|\"$HOME\"|\"$HOME/\"|/Users|/System*|/usr|/bin|/sbin|/Library|/Applications) echo \"Refusing to delete $p\" >&2; exit 1;; esac\n"
             "[ -e \"$p\" ] || [ -L \"$p\" ] || { echo \"No such file: $p\" >&2; exit 2; }\n" +
             std::string(a.get_bool("recursive") ? "rm -rf -- \"$p\"" : "if [ -d \"$p\" ] && [ ! -L \"$p\" ]; then rmdir -- \"$p\" || { echo 'Directory not empty: pass recursive=true' >&2; exit 1; }; else rm -f -- \"$p\"; fi") +
             " && echo deleted";
    } else if (action == "move") {
        need_dest();
        s += "d=" + d + "; mkdir -p \"$(dirname \"$d\")\" && mv " + (overwrite ? "-f" : "-n") + " -- \"$p\" \"$d\" && echo moved";
    } else if (action == "copy") {
        need_dest();
        s += "d=" + d + "; mkdir -p \"$(dirname \"$d\")\" && cp -Rp" + (overwrite ? std::string() : "n") + " -- \"$p\" \"$d\" && echo copied";
    } else if (action == "chmod") {
        if (mode.empty()) throw ToolError("mode is required for chmod");
        s += "chmod " + std::string(a.get_bool("recursive") ? "-R " : "") + mode + " \"$p\" && echo done";
    } else if (action == "symlink") {
        need_dest();
        s += "d=" + d + "; ln -sfn \"$p\" \"$d\" && echo \"linked $d -> $p\"";
    } else if (action == "touch") {
        s += "mkdir -p \"$(dirname \"$p\")\" && touch \"$p\" && echo touched";
    } else if (action == "realpath") {
        s += "cd \"$(dirname \"$p\")\" 2>/dev/null && echo \"$(pwd -P)/$(basename \"$p\")\"";
    } else if (action == "size") {
        s += "du -sh \"$p\" && du -sk \"$p\" | awk '{print $1 \" KiB\"}'";
    } else if (action == "hash") {
        const std::string algo = a.get_string("algorithm", "sha256");
        if (algo == "md5") s += "md5 -q \"$p\"";
        else if (algo == "sha1") s += "shasum -a 1 \"$p\"";
        else s += "shasum -a 256 \"$p\"";
    } else if (action == "unquarantine") {
        s += "xattr -dr com.apple.quarantine \"$p\" 2>/dev/null; xattr -cr \"$p\" 2>/dev/null; echo 'quarantine and extended attributes cleared'";
    } else if (action == "extract") {
        // .zip, .tar(.gz/.bz2/.xz), .xip
        need_dest();
        s += "d=" + d + "; mkdir -p \"$d\" && case \"$p\" in *.zip) ditto -x -k \"$p\" \"$d\";; *.xip) cd \"$d\" && xip --expand \"$p\";; "
             "*) tar -xf \"$p\" -C \"$d\";; esac && echo \"extracted to $d\"";
    } else if (action == "compress") {
        need_dest();
        s += "d=" + d + "; mkdir -p \"$(dirname \"$d\")\" && case \"$d\" in *.zip) ditto -c -k --keepParent \"$p\" \"$d\";; "
             "*) COPYFILE_DISABLE=1 tar -caf \"$d\" -C \"$(dirname \"$p\")\" \"$(basename \"$p\")\";; esac && echo \"created $d\"";
    } else {
        throw ToolError("Unknown action: " + action);
    }
    GuestOptions o;
    o.ctx = &ctx;
    o.timeout_s = std::clamp<double>(a.get_number("timeout_s", action == "download" ? 3600 : 600), 5, 24 * 3600);
    o.killable = true;
    o.progress = action == "download";
    const ProcResult r = guest(s, o);
    if (r.exit_code != 0 || r.timed_out) {
        std::string msg = trim(r.err);
        if (msg.empty()) msg = trim(r.out);
        throw ToolError(r.timed_out ? "Timed out" : msg.empty() ? "Failed (exit code " + std::to_string(r.exit_code) + ")" : msg);
    }
    return ToolResult::text(trim(json::sanitize_utf8(r.out)));
}

// Windows <-> macOS file transfer over SSH (faster and more faithful than the WebDAV mount).
static ToolResult tool_transfer(const Value& a, CallContext& ctx) {
    const std::string direction = a.get_string("direction");
    const std::string win = a.get_string("windows_path");
    const std::string gp = gpath(a.get_string("guest_path"));
    const std::vector<std::string> excludes = a.get_strings("exclude");
    const fs::path wp = fs::path(widen(win));
    const std::wstring tar = [] {
        wchar_t sys[MAX_PATH] = {};
        GetSystemDirectoryW(sys, MAX_PATH);
        return std::wstring(sys) + L"\\tar.exe";
    }();
    const auto t0 = std::chrono::steady_clock::now();
    auto secs = [&] {
        char b[32];
        std::snprintf(b, sizeof(b), "%.1f", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        return std::string(b);
    };
    GuestOptions o;
    o.ctx = &ctx;
    o.timeout_s = std::clamp<double>(a.get_number("timeout_s", 3600), 10, 6 * 3600);
    o.progress = false;
    std::error_code ec;

    if (direction == "upload") {
        if (!fs::exists(wp, ec)) throw ToolError("No such Windows file or folder: " + win);
        if (fs::is_directory(wp, ec)) {
            const fs::path tmp = fs::path(scratch_dir()) / (unique_token("up") + ".tar");
            std::vector<std::string> args = {"-cf", tmp.string()};
            for (const auto& x : excludes) { args.push_back("--exclude"); args.push_back(x); }
            args.push_back("-C");
            args.push_back(narrow(wp.wstring()));
            args.push_back(".");
            ProcOptions po;
            po.ctx = &ctx;
            po.timeout_s = o.timeout_s;
            const ProcResult t = run_process(command_line(tar, args), po);
            if (!t.started || t.exit_code != 0) { fs::remove(tmp, ec); throw ToolError("tar failed: " + trim(t.err) + t.start_error); }
            const auto bytes = fs::file_size(tmp, ec);
            Handle h(CreateFileW(tmp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
            if (!h.h) { fs::remove(tmp, ec); throw ToolError("Couldn't read the archive"); }
            o.stdin_file = h.h;
            const ProcResult r = guest("d=" + gp + "; mkdir -p \"$d\" && tar -xf - -C \"$d\" && echo ok", o);
            h.reset();
            fs::remove(tmp, ec);
            if (r.exit_code != 0) throw ToolError("Upload failed: " + trim(r.err));
            return ToolResult::text("Uploaded folder " + win + " to " + a.get_string("guest_path") + " (" + std::to_string(bytes) +
                                    " bytes as tar, " + secs() + " s).");
        }
        Handle h(CreateFileW(wp.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!h.h) throw ToolError("Couldn't open " + win + " (Windows error " + std::to_string(GetLastError()) + ")");
        const auto bytes = fs::file_size(wp, ec);
        o.stdin_file = h.h;
        std::string script = "f=" + gp + "; [ -d \"$f\" ] && f=\"$f/\"" + q(narrow(wp.filename().wstring())) +
                             "; mkdir -p \"$(dirname \"$f\")\" && cat > \"$f\" && " +
                             (a.get_string("mode").empty() ? std::string() : "chmod " + a.get_string("mode") + " \"$f\" && ") + "echo \"$f\"";
        const ProcResult r = guest(script, o);
        if (r.exit_code != 0) throw ToolError("Upload failed: " + trim(r.err));
        return ToolResult::text("Uploaded " + win + " to " + trim(r.out) + " (" + std::to_string(bytes) + " bytes, " + secs() + " s).");
    }
    if (direction == "download") {
        const std::string kind = trim(guest_ok("f=" + gp + "; if [ -d \"$f\" ]; then echo dir; elif [ -e \"$f\" ]; then echo file; else echo missing; fi", o));
        if (kind == "missing") throw ToolError("No such file in macOS: " + a.get_string("guest_path"));
        if (kind == "dir") {
            fs::create_directories(wp, ec);
            const fs::path tmp = fs::path(scratch_dir()) / (unique_token("down") + ".tar");
            {
                Handle h(CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr));
                if (!h.h) throw ToolError("Couldn't create a temporary file in " + scratch_dir());
                o.stdout_file = h.h;
                std::string script = "cd " + gp + " && COPYFILE_DISABLE=1 tar -cf -";
                for (const auto& x : excludes) script += " --exclude " + q(x);
                script += " .";
                const ProcResult r = guest(script, o);
                if (r.exit_code != 0) { h.reset(); fs::remove(tmp, ec); throw ToolError("Download failed: " + trim(r.err)); }
            }
            const auto bytes = fs::file_size(tmp, ec);
            ProcOptions po;
            po.ctx = &ctx;
            po.timeout_s = o.timeout_s;
            const ProcResult t = run_process(command_line(tar, {"-xf", tmp.string(), "-C", narrow(wp.wstring())}), po);
            fs::remove(tmp, ec);
            if (!t.started || t.exit_code != 0) throw ToolError("Extracting on Windows failed: " + trim(t.err) + t.start_error);
            return ToolResult::text("Downloaded folder " + a.get_string("guest_path") + " to " + win + " (" + std::to_string(bytes) +
                                    " bytes as tar, " + secs() + " s).");
        }
        fs::path dest = wp;
        if (fs::is_directory(dest, ec)) {
            const std::string g = a.get_string("guest_path");
            dest /= widen(g.substr(g.find_last_of('/') + 1));
        }
        fs::create_directories(dest.parent_path(), ec);
        const fs::path part = dest.wstring() + L".part";
        {
            Handle h(CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr));
            if (!h.h) throw ToolError("Couldn't create " + narrow(part.wstring()) + " (Windows error " + std::to_string(GetLastError()) + ")");
            o.stdout_file = h.h;
            const ProcResult r = guest("cat " + gp, o);
            if (r.exit_code != 0) { h.reset(); fs::remove(part, ec); throw ToolError("Download failed: " + trim(r.err)); }
        }
        if (!MoveFileExW(part.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            fs::remove(part, ec);
            throw ToolError("Couldn't write " + narrow(dest.wstring()) + " (Windows error " + std::to_string(GetLastError()) + ")");
        }
        return ToolResult::text("Downloaded " + a.get_string("guest_path") + " to " + narrow(dest.wstring()) + " (" +
                                std::to_string(fs::file_size(dest, ec)) + " bytes, " + secs() + " s).");
    }
    throw ToolError("direction must be upload or download");
}

static ToolResult tool_path(const Value& a, CallContext&) {
    const std::string p = trim(a.get_string("path"));
    Value v = Value::object();
    if (is_windows_path(p)) {
        const std::string rel = wsm::terminal::guest_relative_path_of_windows(p);
        v.set("windows_path", p);
        v.set("guest_path", "~/" + rel);
        v.set("guest_absolute_path", "/Users/wsm/" + rel);
    } else {
        v.set("guest_path", p);
        const std::string w = windows_path_of_guest(p);
        if (!w.empty()) v.set("windows_path", w);
        else v.set("note", "Not on a Windows drive: use the transfer tool to copy it to Windows.");
    }
    v.set("explanation", "macOS reaches Windows drives over WebDAV at ~/Windows/<drive letter>/... (like WSL's /mnt/c). "
                         "It works for reading and writing, but builds are much faster on the macOS disk: copy projects with transfer.");
    return result_with(json_text(v), v);
}

// =====================================================================================
// registration
// =====================================================================================

void register_core_tools(Server& s) {
    s.add({"runtime", "macOS runtime",
           "Manage the macOS runtime (the VM WSM runs). Actions: status; start (boot or resume and wait until macOS answers); "
           "stop; restart; sleep (pause); log (QEMU log tail); setup_plan (what installing macOS needs: download size, disk, "
           "time); setup (install macOS: downloads it from Apple, 40-60 min; requires license_accepted=true after the user "
           "accepts Apple's macOS license; wait=true follows progress); setup_progress; resources (get, or set cpus/"
           "memory_mb, applied at the next start: Xcode wants 8192+ MB); keep_awake (mode auto|on|off: WSM pauses an idle "
           "runtime; auto keeps it awake while tools are used and background jobs run). Other tools start the runtime "
           "automatically when needed.",
           Schema()
               .str("action", "What to do", true, {"status", "start", "stop", "restart", "sleep", "log", "setup_plan", "setup",
                                                    "setup_progress", "resources", "keep_awake"})
               .boolean("license_accepted", "setup: the user has read and accepted Apple's macOS license (https://www.apple.com/legal/sla/)")
               .boolean("wait", "setup: wait for it to finish, reporting progress")
               .number("timeout_s", "setup with wait: how long to follow (default 3600)")
               .integer("cpus", "resources: CPU cores for macOS")
               .integer("memory_mb", "resources: memory for macOS in MB (multiple of 256)")
               .str("mode", "keep_awake: auto, on or off", false, {"auto", "on", "off"}),
           annotations(false, false), tool_runtime});

    s.add({"daemon_api", "WSM service API",
           "Call the WSM service's local HTTP API directly (advanced; everything the WSM window can do). Useful paths: "
           "GET /api/vm/status, /api/system, /api/apps (WSM's app library), /api/windows, /api/stream/status, "
           "/api/settings/*, /api/update/status, /api/usb/devices; POST /api/apps/launch (body: bundle id), "
           "/api/apps/install (body: path), /api/usb/attach, /api/diagnostics/export, /api/vm/compact.",
           Schema()
               .str("method", "GET or POST", false, {"GET", "POST"})
               .str("path", "Path starting with /api/", true)
               .any("body", "POST body: a string, or JSON that is sent serialized")
               .number("timeout_s", "Seconds to wait (default 60)"),
           annotations(false, true, false, false), tool_daemon_api});

    s.add({"shell", "Run a macOS command",
           "Run a shell command in macOS and return its exit code, stdout and stderr. Runs as the user 'wsm' in a login "
           "shell (PATH includes Homebrew; Xcode tools like xcodebuild, xcrun, swift, git work). Passwordless sudo is "
           "available (sudo=true or 'sudo' in the command). cwd/paths: macOS paths, '~/...', or Windows paths like "
           "C:\\proj (reached over WebDAV at ~/Windows/C/proj; copy large projects with transfer for faster builds). "
           "The command is ended on timeout (default 600 s). For long builds, servers, simulators or anything to "
           "check on later, use the job tool instead. Output beyond max_output_chars keeps the head and the tail.",
           Schema()
               .str("command", "Shell command or script", true)
               .str("cwd", "Working directory (default: home)")
               .string_map("env", "Environment variables to set")
               .str("stdin", "Text sent to the command's standard input")
               .str("shell", "zsh (default), bash or sh", false, {"zsh", "bash", "sh"})
               .boolean("sudo", "Run as root")
               .boolean("login", "Login shell environment (default true)")
               .number("timeout_s", "Seconds before the command is stopped (default 600)")
               .integer("max_output_chars", "Output kept per stream (default 30000)"),
           annotations(false, true, false, true), tool_shell});

    s.add({"job", "Background jobs in macOS",
           "Run long commands in the background in macOS and check on them: builds, test runs, dev servers, log streams, "
           "simulator recordings. Jobs keep running when this call returns and survive disconnects; output goes to a log. "
           "Actions: start (command, cwd, env, shell, sudo, name; wait_s/until_pattern to wait right away), status/output "
           "(new output from offset; without offset, the tail), wait (until it exits, until_pattern (extended regex) "
           "matches new output, or timeout_s), stop (signal, default TERM then KILL), list, remove (id, or 'finished'). "
           "Results always carry running and exit_code (null while running); wait adds reason (exited, matched, "
           "timeout, lost). Lines redrawn with \\r keep only their last state (strip_cr=false for the raw bytes); "
           "tail_lines trims to the last N lines.",
           Schema()
               .str("action", "What to do", true, {"start", "status", "output", "wait", "stop", "list", "remove"})
               .str("id", "Job id (from start or list)")
               .str("command", "start: shell command")
               .str("name", "start: a label")
               .str("cwd", "start: working directory")
               .string_map("env", "start: environment variables")
               .str("shell", "start: zsh (default), bash or sh", false, {"zsh", "bash", "sh"})
               .boolean("sudo", "start: run as root")
               .number("wait_s", "start: wait up to this long before returning (like wait)")
               .str("until_pattern", "wait/start: stop waiting when the output matches this extended regex")
               .number("timeout_s", "wait: seconds (default 300)")
               .integer("offset", "output/wait: byte offset in the job's output to read from")
               .boolean("strip_cr", "output/wait: keep only the last redraw of lines rewritten with \\r, e.g. progress bars (default true)")
               .integer("tail_lines", "output/wait: return only the last N lines")
               .integer("max_chars", "Output returned (default 20000)")
               .str("signal", "stop: TERM (default), INT, KILL, HUP, QUIT, USR1, USR2")
               .boolean("force", "stop: KILL if it is still running 5 s after the signal (default true)"),
           annotations(false, true, false, true), tool_job});

    s.add({"host_shell", "Run a Windows command",
           "Run a command on the Windows PC that hosts WSM (PowerShell by default, or pwsh/cmd): for Windows-side "
           "files, tools and checks. Ended on timeout (with anything it started).",
           Schema()
               .str("command", "Command or script", true)
               .str("shell", "powershell (default), pwsh or cmd", false, {"powershell", "pwsh", "cmd"})
               .str("cwd", "Working directory (Windows path)")
               .string_map("env", "Environment variables to set")
               .str("stdin", "Text sent to standard input")
               .number("timeout_s", "Seconds (default 300)")
               .integer("max_output_chars", "Output kept per stream (default 30000)"),
           annotations(false, true, false, true), tool_host_shell});

    s.add({"file_read", "Read a macOS file",
           "Read a file in macOS (or on a Windows drive via C:\\...). Text comes back as text (line_numbers optional), "
           "images (png/jpg/gif/heic...) as images, other binary data as base64. Large files: choose a byte range "
           "(offset/length) or lines (start_line/line_count).",
           Schema()
               .str("path", "File path", true)
               .integer("offset", "Byte offset to start at")
               .integer("length", "Bytes to read")
               .integer("start_line", "First line (1-based) to read")
               .integer("line_count", "Number of lines from start_line")
               .boolean("line_numbers", "Prefix lines with their numbers")
               .str("encoding", "auto (default), text, base64 or image", false, {"auto", "text", "base64", "image"})
               .integer("max_bytes", "Most bytes to read (default 262144)")
               .integer("max_width", "Images: largest width/height returned (default 1568)"),
           annotations(true, false, true, false), tool_file_read});

    s.add({"file_write", "Write a macOS file",
           "Create or overwrite (or append to) a file in macOS with text or base64 content. Creates parent folders.",
           Schema()
               .str("path", "File path", true)
               .str("content", "Text content")
               .str("content_base64", "Binary content as base64 (instead of content)")
               .boolean("append", "Append instead of overwriting")
               .boolean("create_dirs", "Create parent folders (default true)")
               .str("mode", "Permissions to set, octal (e.g. 755 for scripts)"),
           annotations(false, true, true, false), tool_file_write});

    s.add({"file_edit", "Edit a macOS file",
           "Replace exact text in a file in macOS. Each old_string must match exactly once unless replace_all is set; "
           "nothing is written if any edit fails. Several edits apply in order.",
           Schema()
               .str("path", "File path", true)
               .str("old_string", "Text to replace")
               .str("new_string", "Replacement text")
               .boolean("replace_all", "Replace every occurrence")
               .array_of("edits", "Several edits: [{old_string, new_string, replace_all}]",
                         obj({{"type", "object"},
                              {"properties", obj({{"old_string", obj({{"type", "string"}})},
                                                  {"new_string", obj({{"type", "string"}})},
                                                  {"replace_all", obj({{"type", "boolean"}})}})},
                              {"required", arr({"old_string", "new_string"})}})),
           annotations(false, true, false, false), tool_file_edit});

    s.add({"file_list", "List a macOS folder",
           "List a folder in macOS: type, size, modified time and name, optionally recursive (depth), filtered by a "
           "name glob (pattern) and type. Hidden files are skipped unless include_hidden.",
           Schema()
               .str("path", "Folder (default: home)")
               .integer("depth", "Levels to descend (default 1)")
               .str("pattern", "Name glob, e.g. *.swift")
               .str("type", "any (default), file or dir", false, {"any", "file", "dir"})
               .boolean("include_hidden", "Include dot files and folders")
               .integer("max_entries", "Most entries (default 500)"),
           annotations(true, false, true, false), tool_file_list});

    s.add({"file_search", "Search file contents",
           "Search file contents in macOS with grep (extended regex, or fixed strings): matching lines as path:line:text. "
           "Skips binary files and, by default, .git, node_modules, DerivedData, build, Pods, .build, .swiftpm.",
           Schema()
               .str("pattern", "Regex (or text with fixed_strings)", true)
               .str("path", "File or folder (default: home)")
               .strings("include", "File name globs to search, e.g. [\"*.swift\", \"*.m\"]")
               .strings("exclude_dirs", "Folder names to skip (replaces the default list)")
               .boolean("fixed_strings", "Pattern is plain text")
               .boolean("ignore_case", "Case-insensitive")
               .integer("context", "Lines of context around matches")
               .boolean("files_only", "Only list matching files")
               .integer("max_results", "Most result lines (default 200)")
               .number("timeout_s", "Seconds (default 120)"),
           annotations(true, false, true, false), tool_file_search});

    s.add({"file_ops", "File operations in macOS",
           "File management in macOS. Actions: stat, exists, mkdir, delete (recursive for folders), move, copy "
           "(folders and app bundles too), chmod, symlink (destination -> path), touch, realpath, size, hash "
           "(algorithm sha256|sha1|md5), unquarantine (clear quarantine attributes, e.g. on downloaded apps), extract "
           "(zip/tar/xip into destination), compress (path into destination .zip or .tar.gz), download (url into "
           "path, fetched by macOS itself; a folder path keeps the URL's file name; sha256 checks it, headers adds "
           "request headers, mode sets permissions; the file appears only when complete and verified). To send a "
           "file from another machine, PUT it to wsm remote: curl -T FILE -H 'Authorization: Bearer TOKEN' "
           "'https://HOST:17430/api/files?path=~/dir/name&sha256=...' (answers path, size, sha256).",
           Schema()
               .str("action", "What to do", true, {"stat", "exists", "mkdir", "delete", "move", "copy", "chmod", "symlink", "touch",
                                                    "realpath", "size", "hash", "unquarantine", "extract", "compress", "download"})
               .str("url", "download: http(s) URL")
               .str("sha256", "download: expected SHA-256 (hex); a mismatch deletes the file")
               .string_map("headers", "download: extra request headers, e.g. {\"Authorization\": \"Bearer ...\"}")
               .str("path", "The file or folder", true)
               .str("destination", "move/copy/symlink/extract/compress: the target")
               .boolean("recursive", "delete/chmod: include folder contents")
               .boolean("overwrite", "move/copy: replace existing (default true)")
               .str("mode", "chmod/mkdir: octal permissions")
               .str("algorithm", "hash: sha256 (default), sha1 or md5")
               .number("timeout_s", "Seconds (default 600)"),
           annotations(false, true, false, false), tool_file_ops});

    s.add({"transfer", "Copy files between Windows and macOS",
           "Copy a file or folder between Windows and macOS over SSH (fast; folders go as tar, keeping permissions and "
           "symlinks). upload: windows_path -> guest_path (a folder's contents go into guest_path; a file into "
           "guest_path, or into it if it is a folder). download: guest_path -> windows_path. exclude: patterns to skip "
           "(e.g. .git, node_modules, DerivedData).",
           Schema()
               .str("direction", "upload (Windows to macOS) or download (macOS to Windows)", true, {"upload", "download"})
               .str("windows_path", "Path on Windows", true)
               .str("guest_path", "Path in macOS", true)
               .strings("exclude", "Patterns to leave out (folders)")
               .str("mode", "upload of a file: octal permissions to set")
               .number("timeout_s", "Seconds (default 3600)"),
           annotations(false, true, true, false), tool_transfer});

    s.add({"path", "Translate paths",
           "Translate between Windows paths and the macOS paths that reach them (C:\\x <-> ~/Windows/C/x).",
           Schema().str("path", "A Windows or macOS path", true), annotations(true, false, true, false), tool_path});
}

} // namespace wsm::mcp

// =====================================================================================
// entry point
// =====================================================================================

namespace wsm::mcp {

static const char* kInstructions =
    "WSM runs macOS in a virtual machine on this Windows PC (the 'runtime'). These tools work inside it: "
    "shell runs commands (Xcode tools included), job runs long ones in the background, file_* and transfer handle "
    "files, screenshot/mouse/keyboard/ui/window/app drive the macOS desktop, and xcode/simulator/signing build, "
    "sign and test iOS and macOS apps. Tools start the runtime when needed (the first call can take a minute or "
    "more). Paths: macOS paths and ~/..., or Windows paths (C:\\...) which macOS reaches over a slower network "
    "mount; for builds, transfer the project into macOS first. For GUI work: take a screenshot, then click with "
    "coordinates from that image (mouse uses the latest screenshot's coordinates by default).";

std::unique_ptr<Server> build_server(const std::set<std::string>& only, const std::set<std::string>& disabled) {
    Server full("wsm", wsm::kWsmVersion, kInstructions);
    register_core_tools(full);
    register_gui_tools(full);
    register_dev_tools(full);
    auto server = std::make_unique<Server>("wsm", wsm::kWsmVersion, kInstructions);
    for (const auto& t : full.tools()) {
        if (!only.empty() && !only.count(t.name)) continue;
        if (disabled.count(t.name)) continue;
        server->add(t);
    }
    server->set_async(true);
    return server;
}

void start_keep_awake() {
    static std::once_flag once;
    std::call_once(once, [] { std::thread(keep_awake_loop).detach(); });
}

int run_stdio(int argc, char** argv) {
    std::set<std::string> disabled, only;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        auto list = [](const std::string& v, std::set<std::string>& out) {
            std::string cur;
            for (char c : v + ",") { if (c == ',') { if (!cur.empty()) out.insert(trim(cur)); cur.clear(); } else cur += c; }
        };
        if (arg.rfind("--disable=", 0) == 0) list(arg.substr(10), disabled);
        else if (arg.rfind("--only=", 0) == 0) list(arg.substr(7), only);
        else if (arg == "--no-keep-awake") g_keep_awake_mode = -1;
        else if (arg == "--help" || arg == "-h") {
            std::cerr << "wsm mcp [--only=tool,...] [--disable=tool,...] [--no-keep-awake]\n"
                         "Serves the Model Context Protocol on stdin/stdout. See docs/MCP.md.\n";
            return 0;
        }
    }

    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);

    std::unique_ptr<Server> built = build_server(only, disabled);
    Server& server = *built;
    server.set_sink([](const std::string& line) {
        std::fwrite(line.data(), 1, line.size(), stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
    });
    start_keep_awake();
    std::cerr << "wsm mcp " << wsm::kWsmVersion << ": " << server.tools().size() << " tools, WSM root " << wsm_root() << "\n";

    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        server.handle_line(line);
    }
    server.wait_idle();
    return 0;
}

} // namespace wsm::mcp
