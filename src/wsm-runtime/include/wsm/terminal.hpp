#pragma once
// Terminal mode: pure helpers behind `wsm shell`, `wsm exec` and `wsm ssh-config`.
//
// The runtime is reached over WSM's own SSH forward (127.0.0.1:<ssh_port> -> macOS :22) as the
// `wsm` user, with the key WSM made during setup. These helpers only build strings, so they are
// unit-tested without a runtime (tests/wsm_terminal_tests.cpp).
#include <string>
#include <vector>

namespace wsm::terminal {

// One POSIX shell word: 'it'\''s' -- safe for any byte sequence zsh/sh will see.
inline std::string posix_quote(const std::string& s) {
    if (!s.empty() && s.find_first_not_of(
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789@%_+=:,./-") == std::string::npos)
        return s;
    std::string o = "'";
    for (char c : s) {
        if (c == '\'') o += "'\\''";
        else o += c;
    }
    return o + "'";
}

// Joins an argv so the remote shell sees exactly these arguments (docker-exec semantics).
inline std::string posix_join(const std::vector<std::string>& argv) {
    std::string o;
    for (const auto& a : argv) {
        if (!o.empty()) o += ' ';
        o += posix_quote(a);
    }
    return o;
}

// One Windows command-line argument, as CommandLineToArgvW / the MSVC CRT parse it back.
inline std::string windows_quote(const std::string& s) {
    if (!s.empty() && s.find_first_of(" \t\n\v\"") == std::string::npos) return s;
    std::string o = "\"";
    size_t backslashes = 0;
    for (char c : s) {
        if (c == '\\') { ++backslashes; continue; }
        if (c == '"') { o.append(backslashes * 2 + 1, '\\'); o += '"'; }
        else { o.append(backslashes, '\\'); o += c; }
        backslashes = 0;
    }
    o.append(backslashes * 2, '\\');
    return o + "\"";
}

// C:\Users\x\proj -> Windows/C/Users/x/proj, relative to the guest's $HOME (WSM mounts the
// Windows drives there over WebDAV, like WSL's /mnt/c). Empty for UNC and other forms.
inline std::string guest_relative_path_of_windows(const std::string& path) {
    if (path.size() < 2 || path[1] != ':') return {};
    char drive = path[0];
    if (drive >= 'a' && drive <= 'z') drive = static_cast<char>(drive - 'a' + 'A');
    if (drive < 'A' || drive > 'Z') return {};
    if (path.size() > 2 && path[2] != '\\' && path[2] != '/') return {};
    std::string rest = path.size() > 3 ? path.substr(3) : std::string{};
    for (auto& c : rest) if (c == '\\') c = '/';
    while (!rest.empty() && rest.back() == '/') rest.pop_back();
    return "Windows/" + std::string(1, drive) + (rest.empty() ? "" : "/" + rest);
}

struct RemoteCommand {
    // Guest directory to start in. Relative paths are taken from $HOME. Empty: stay in $HOME.
    std::string cwd;
    // When cwd is a translated Windows path: fall back to $HOME (with a note) instead of failing.
    bool cwd_optional = false;
    // Empty: an interactive login shell. Otherwise a shell script run by a login zsh, so PATH
    // includes /usr/local/bin and /opt/homebrew/bin as Terminal.app would have it.
    std::string script;
};

// The command string handed to ssh. It always runs through a login zsh: macOS's non-login SSH
// PATH is only /usr/bin:/bin:/usr/sbin:/sbin.
inline std::string build_remote_command(const RemoteCommand& rc) {
    std::string cd;
    if (!rc.cwd.empty()) {
        const bool absolute = rc.cwd[0] == '/';
        const std::string dir = absolute ? posix_quote(rc.cwd) : "\"$HOME\"/" + posix_quote(rc.cwd);
        if (rc.cwd_optional)
            cd = "cd " + dir + " 2>/dev/null || echo " +
                 posix_quote("wsm: " + rc.cwd + " is not available in macOS; starting in ~") + " >&2; ";
        else
            cd = "cd " + dir + " || exit 1; ";
    }
    // Interactive: ssh's own login shell already is one; only a start directory needs a command.
    if (rc.script.empty()) return cd.empty() ? std::string{} : cd + "exec zsh -l";
    return "exec zsh -lc " + posix_quote(cd + rc.script);
}

// ssh.exe arguments (after the executable) for WSM's runtime.
inline std::vector<std::string> ssh_arguments(const std::string& key_path, int port, bool tty,
                                              const std::string& remote_command) {
    std::vector<std::string> a = {
        "-i", key_path,
        "-p", std::to_string(port),
        "-o", "IdentitiesOnly=yes",
        "-o", "BatchMode=yes",
        "-o", "StrictHostKeyChecking=no",
        "-o", "UserKnownHostsFile=NUL",
        "-o", "LogLevel=ERROR",
        "-o", "ServerAliveInterval=30",
        tty ? "-t" : "-T",
        "wsm@127.0.0.1",
    };
    if (!remote_command.empty()) a.push_back(remote_command);
    return a;
}

// A Host block for ~/.ssh/config: plain ssh, scp, rsync and editors' remote-SSH then work too.
inline std::string ssh_config_block(const std::string& host_alias, const std::string& key_path, int port) {
    return "Host " + host_alias + "\n"
           "    HostName 127.0.0.1\n"
           "    Port " + std::to_string(port) + "\n"
           "    User wsm\n"
           "    IdentityFile \"" + key_path + "\"\n"
           "    IdentitiesOnly yes\n"
           "    StrictHostKeyChecking no\n"
           "    UserKnownHostsFile NUL\n"
           "    LogLevel ERROR\n"
           "    ServerAliveInterval 30\n";
}

// Minimal readers for wsmd's flat JSON replies.
inline std::string json_string(const std::string& json, const std::string& key) {
    const std::string needle = "\"" + key + "\":\"";
    auto k = json.find(needle);
    if (k == std::string::npos) return {};
    std::string o;
    for (size_t i = k + needle.size(); i < json.size(); ++i) {
        char c = json[i];
        if (c == '"') return o;
        if (c == '\\' && i + 1 < json.size()) {
            char e = json[++i];
            if (e == 'n') o += '\n';
            else if (e == 't') o += '\t';
            else if (e == 'r') o += '\r';
            else if (e == 'u' && i + 4 < json.size()) { o += '?'; i += 4; }
            else o += e;
        } else {
            o += c;
        }
    }
    return o;
}

inline long long json_number(const std::string& json, const std::string& key, long long fallback = 0) {
    const std::string needle = "\"" + key + "\":";
    auto k = json.find(needle);
    if (k == std::string::npos) return fallback;
    k += needle.size();
    if (k >= json.size() || (json[k] != '-' && (json[k] < '0' || json[k] > '9'))) return fallback;
    return std::stoll(json.substr(k, 24));
}

inline bool json_bool(const std::string& json, const std::string& key) {
    return json.find("\"" + key + "\":true") != std::string::npos;
}

// wsmd writes this file when setup has finished. Until then, a runtime that exists (state other
// than not_installed) holds an unfinished install: only setup may continue it, and it must not be
// booted as a runtime.
inline std::string setup_ready_marker(const std::string& root) {
    return root + "\\runtime\\config\\runtime-ready.json";
}

enum class SetupAction {
    Follow,            // setup is running: follow its progress
    AlreadyInstalled,  // setup finished earlier: nothing to do
    Resume,            // an unfinished install exists: setup continues it
    Begin,             // nothing yet: a fresh setup
};

inline SetupAction setup_action(bool busy, bool runtime_exists, bool setup_finished) {
    if (busy) return SetupAction::Follow;
    if (setup_finished) return SetupAction::AlreadyInstalled;
    return runtime_exists ? SetupAction::Resume : SetupAction::Begin;
}

// The environment wsmd gives reims-ctl, so `wsm reims-ctl` controls the same VMs: data and cache
// under WSM's folder, and (installations made since registries were isolated) WSM's own registry.
inline std::vector<std::pair<std::string, std::string>> reims_ctl_environment(const std::string& root,
                                                                              bool isolated_registry) {
    std::vector<std::pair<std::string, std::string>> env = {
        {"XDG_DATA_HOME", root + "\\runtime"},
        {"XDG_CACHE_HOME", root + "\\cache"},
        // WSM opens each VM's QMP at <vm>\qmp.sock: reims-ctl since 2026-12-06 puts it under %TEMP%
        // on Windows unless this asks for the VM's directory (WSM's reims-vgpu, e473e5f4d).
        {"REIMS_CTL_QMP_IN_VM_DIR", "1"},
    };
    if (isolated_registry) env.push_back({"REIMS_CTL_CONFIG_DIR", root + "\\runtime\\config\\reims-ctl"});
    return env;
}

} // namespace wsm::terminal
