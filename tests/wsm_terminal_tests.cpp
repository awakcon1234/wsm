// Terminal mode: quoting, path translation, remote commands and SSH-session ownership.
#include "wsm/ssh_sessions.hpp"
#include "wsm/terminal.hpp"

#include <shellapi.h>

#include <iostream>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { ++failures; std::cerr << "FAIL " << __LINE__ << ": " #cond "\n"; } } while (0)

namespace term = wsm::terminal;

static std::vector<std::string> parse_windows_command_line(const std::string& line) {
    std::wstring w(line.begin(), line.end());   // ASCII fixtures only
    int n = 0;
    LPWSTR* argv = CommandLineToArgvW(w.c_str(), &n);
    std::vector<std::string> out;
    for (int i = 0; i < n; ++i) {
        std::wstring a = argv[i];
        out.emplace_back(a.begin(), a.end());
    }
    LocalFree(argv);
    return out;
}

int main() {
    // POSIX quoting
    CHECK(term::posix_quote("xcodebuild") == "xcodebuild");
    CHECK(term::posix_quote("-scheme") == "-scheme");
    CHECK(term::posix_quote("My App") == "'My App'");
    CHECK(term::posix_quote("it's") == "'it'\\''s'");
    CHECK(term::posix_quote("") == "''");
    CHECK(term::posix_quote("$HOME") == "'$HOME'");
    CHECK(term::posix_join({"xcodebuild", "-scheme", "My App", "test"}) == "xcodebuild -scheme 'My App' test");

    // Windows quoting survives the system's own command-line parser.
    const std::vector<std::string> args = {
        "plain", "with space", "quote\"inside", "trailing\\", "back\\\\slash \"q\"", "",
        "exec zsh -lc 'cd \"$HOME\"/'\\''x'\\''; true'",
    };
    std::string line = "prog.exe";
    for (const auto& a : args) line += " " + term::windows_quote(a);
    const auto parsed = parse_windows_command_line(line);
    CHECK(parsed.size() == args.size() + 1);
    for (size_t i = 0; i < args.size() && i + 1 < parsed.size(); ++i) {
        if (parsed[i + 1] != args[i]) { ++failures; std::cerr << "FAIL windows_quote round trip: [" << args[i] << "] -> [" << parsed[i + 1] << "]\n"; }
    }

    // Windows folder -> guest folder under $HOME
    CHECK(term::guest_relative_path_of_windows("C:\\Users\\x\\proj") == "Windows/C/Users/x/proj");
    CHECK(term::guest_relative_path_of_windows("d:\\") == "Windows/D");
    CHECK(term::guest_relative_path_of_windows("E:") == "Windows/E");
    CHECK(term::guest_relative_path_of_windows("C:/a/b/") == "Windows/C/a/b");
    CHECK(term::guest_relative_path_of_windows("\\\\server\\share").empty());
    CHECK(term::guest_relative_path_of_windows("C:relative").empty());

    // Remote commands
    term::RemoteCommand interactive;
    CHECK(term::build_remote_command(interactive).empty());
    interactive.cwd = "Windows/C/My Proj";
    interactive.cwd_optional = true;
    const auto shell = term::build_remote_command(interactive);
    CHECK(shell.find("cd \"$HOME\"/'Windows/C/My Proj' 2>/dev/null || echo ") == 0);
    const std::string tail = "; exec zsh -l";
    CHECK(shell.size() > tail.size() && shell.compare(shell.size() - tail.size(), tail.size(), tail) == 0);

    term::RemoteCommand exec;
    exec.cwd = "/tmp";
    exec.script = term::posix_join({"xcodebuild", "-scheme", "My App"});
    CHECK(term::build_remote_command(exec) == "exec zsh -lc 'cd /tmp || exit 1; xcodebuild -scheme '\\''My App'\\'''");

    term::RemoteCommand home_only;
    home_only.script = "uname -a";
    CHECK(term::build_remote_command(home_only) == "exec zsh -lc 'uname -a'");

    const auto ssh = term::ssh_arguments("C:\\k\\id", 2223, true, "true");
    CHECK(ssh.size() >= 4 && ssh[0] == "-i" && ssh[1] == "C:\\k\\id" && ssh[2] == "-p" && ssh[3] == "2223");
    CHECK(ssh.back() == "true" && ssh[ssh.size() - 2] == "wsm@127.0.0.1" && ssh[ssh.size() - 3] == "-t");
    CHECK(term::ssh_arguments("k", 2222, false, "").back() == "wsm@127.0.0.1");
    CHECK(term::ssh_config_block("wsm", "C:\\k\\id", 2222).find("Port 2222\n") != std::string::npos);

    // wsmd JSON readers
    const std::string status = "{\"state\":\"ready\",\"legacy_state\":\"running\",\"pid\":42,\"ok\":true,"
                               "\"last_error\":\"a \\\"b\\\"\\nc\",\"neg\":-3}";
    CHECK(term::json_string(status, "state") == "ready");
    CHECK(term::json_string(status, "legacy_state") == "running");
    CHECK(term::json_string(status, "last_error") == "a \"b\"\nc");
    CHECK(term::json_string(status, "missing").empty());
    CHECK(term::json_number(status, "pid") == 42);
    CHECK(term::json_number(status, "neg") == -3);
    CHECK(term::json_number(status, "missing", 7) == 7);
    CHECK(term::json_bool(status, "ok"));
    CHECK(!term::json_bool(status, "state"));

    // Setup: an existing but unfinished runtime is resumed, never reported as installed.
    using SA = term::SetupAction;
    CHECK(term::setup_action(true, true, false) == SA::Follow);
    CHECK(term::setup_action(true, false, false) == SA::Follow);
    CHECK(term::setup_action(false, true, true) == SA::AlreadyInstalled);
    CHECK(term::setup_action(false, true, false) == SA::Resume);
    CHECK(term::setup_action(false, false, false) == SA::Begin);
    CHECK(term::setup_ready_marker("D:\\Apps\\wsm") == "D:\\Apps\\wsm\\runtime\\config\\runtime-ready.json");

    // reims-ctl sees the same VMs as wsmd.
    const auto iso = term::reims_ctl_environment("D:\\W", true);
    CHECK(iso.size() == 4 && iso[0].first == "XDG_DATA_HOME" && iso[0].second == "D:\\W\\runtime");
    CHECK(iso[1].second == "D:\\W\\cache" && iso[3].first == "REIMS_CTL_CONFIG_DIR" &&
          iso[3].second == "D:\\W\\runtime\\config\\reims-ctl");
    // WSM finds each VM's QMP socket in the VM's directory (reims-ctl's default moved it to %TEMP%).
    CHECK(iso[2].first == "REIMS_CTL_QMP_IN_VM_DIR" && iso[2].second == "1");
    CHECK(term::reims_ctl_environment("D:\\W", false).size() == 3);

    // SSH sessions: connections owned by wsmd's own children don't count.
    const uint32_t wsmd = 100;
    const std::unordered_map<uint32_t, uint32_t> parents = {
        {100, 4}, {200, 100}, {201, 200}, {300, 50}, {50, 4}, {400, 400}, {500, 501}, {501, 500},
    };
    CHECK(wsm::runtime::process_descends_from(200, wsmd, parents));
    CHECK(wsm::runtime::process_descends_from(201, wsmd, parents));
    CHECK(!wsm::runtime::process_descends_from(300, wsmd, parents));
    CHECK(!wsm::runtime::process_descends_from(400, wsmd, parents));   // self-parented
    CHECK(!wsm::runtime::process_descends_from(500, wsmd, parents));   // PID-reuse cycle
    CHECK(!wsm::runtime::process_descends_from(999, wsmd, parents));   // parent already gone
    CHECK(wsm::runtime::count_external_owners({200, 201, 300, 999}, wsmd, parents) == 2);
    CHECK(wsm::runtime::count_user_ssh_sessions(1) == 0);              // live table: nothing on port 1

    if (failures) { std::cerr << failures << " check(s) failed\n"; return 1; }
    std::cout << "Terminal mode helpers: all checks passed.\n";
    return 0;
}
