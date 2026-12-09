#pragma once
// Shared by the MCP server's source files (mcp_server.cpp and mcp_tools_*.cpp).

#include "wsm/json.hpp"
#include "wsm/mcp_image.hpp"
#include "wsm/mcp_input.hpp"
#include "wsm/mcp_protocol.hpp"

#include <windows.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace wsm::mcp {

// ---- text ----
std::wstring widen(const std::string& s);
std::string narrow(const std::wstring& w);
std::string q(const std::string& s);                  // POSIX shell single-quoting
std::string trim(const std::string& s);
std::vector<std::string> split_lines(const std::string& s);
// Long output: the head and the tail, with a note of what was left out.
std::string clip(const std::string& s, size_t max_chars);
std::string json_text(const Value& v);                // pretty enough for an agent to read

// ---- paths ----
// A path as a guest shell expression: "~/x", "/abs", "C:\win\path" (the WebDAV mount in
// ~/Windows/C/...), or relative to the guest home.
std::string gpath(const std::string& path);
// "~/Windows/C/x" or "/Users/wsm/Windows/C/x" -> "C:\x"; empty when not on a Windows drive.
std::string windows_path_of_guest(const std::string& guest_path);
std::string wsm_root();
std::string scratch_dir();                            // <root>\cache\tmp\mcp (created)

// ---- processes ----
struct ProcOptions {
    std::string stdin_data;
    HANDLE stdin_file = nullptr;        // instead of stdin_data
    HANDLE stdout_file = nullptr;       // instead of capturing stdout
    std::wstring cwd;
    std::wstring environment;           // a CreateProcess environment block, or empty to inherit
    double timeout_s = 120;             // <= 0: none
    size_t capture_limit = 32u << 20;   // bytes kept per stream
    CallContext* ctx = nullptr;         // cancellation and progress
    bool progress = false;              // report output lines as progress
    std::function<void()> on_kill;      // after a timeout or cancel killed the process
};
struct ProcResult {
    bool started = false;
    std::string start_error;
    int exit_code = -1;
    bool timed_out = false, cancelled = false;
    std::string out, err;
    unsigned long long out_bytes = 0, err_bytes = 0;
    double seconds = 0;
};
std::wstring command_line(const std::wstring& exe, const std::vector<std::string>& args);
ProcResult run_process(const std::wstring& cmdline, const ProcOptions& o);

// ---- the guest (macOS) ----
struct GuestOptions {
    std::string stdin_data;
    HANDLE stdin_file = nullptr;
    HANDLE stdout_file = nullptr;
    double timeout_s = 120;
    bool login = false;      // through a login zsh (Homebrew and other PATH additions)
    bool killable = false;   // on timeout/cancel, kill what the command started in macOS too
    CallContext* ctx = nullptr;
    bool progress = false;
};
// Runs a shell script in macOS over SSH (after making sure the runtime is up).
ProcResult guest(const std::string& script, const GuestOptions& o = {});
// The same, but the script must succeed: its stdout, or a ToolError with its stderr.
std::string guest_ok(const std::string& script, const GuestOptions& o = {});
// JavaScript for Automation in the user's GUI session; args arrive as JSON in argv[0].
// The script's run() return value (a string) is the result.
std::string jxa(const std::string& script, const Value& args, double timeout_s = 60);
Value jxa_json(const std::string& script, const Value& args, double timeout_s = 60);
// Throws unless the runtime is running and answers SSH; starts or resumes it as needed.
void ensure_runtime(CallContext* ctx = nullptr);
void note_activity();
// ssh.exe command line for the runtime with extra options (e.g. -N -L ...) and a remote command.
std::wstring guest_ssh_command(const std::vector<std::string>& options, const std::string& remote);
// Starts a process with no console I/O that ends when the server does. nullptr on failure.
HANDLE spawn_background(const std::wstring& cmdline);
// The job tool (background commands in macOS), for tools that start jobs.
ToolResult run_job_tool(const Value& args, CallContext& ctx);
// A guest helper: killtree PID SIGNAL
extern const char* kShellKillTree;

// ---- iOS Simulator UI (mcp_simui.cpp) ----
// The helper's shell command: args {action, device, ...}; prints {"text", "data"} as JSON.
std::string simulator_ui_command(const Value& args);
// Runs it; its JSON result, or a ToolError with its message.
Value simulator_ui(const Value& args, CallContext* ctx, double timeout_s);
// A simulator screenshot as a tool result (the screenshot tool with target=simulator).
ToolResult simulator_screenshot(const Value& a, CallContext& ctx);

// ---- QEMU (host side: needs no macOS permissions) ----
// One QMP command on the runtime's monitor socket, retried briefly while another client has it.
bool qmp_execute(const std::string& cmd, std::string& response, std::string& error);

// ---- results ----
// An image (PNG/JPEG) plus a text description, for the agent to look at.
ToolResult image_tool_result(const image::Image& img, const std::string& format, int quality, const std::string& text,
                             Value structured);
ToolResult result_with(const std::string& text, Value structured);
ToolResult process_result(const ProcResult& r, size_t max_chars, const std::string& extra = {});

// ---- registration ----
void register_core_tools(Server& s);
void register_gui_tools(Server& s);
void register_dev_tools(Server& s);

} // namespace wsm::mcp
