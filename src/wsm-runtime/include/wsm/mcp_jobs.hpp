#pragma once
// The MCP `job` tool's background jobs, read and controlled from Windows for the Jobs views of the
// manager and of wsm remote (wsmd's /api/mcp/jobs endpoints).
//
// A job lives in macOS at ~/.wsm-mcp/jobs/<id>/ (written by the job tool, mcp_server.cpp):
//   run.sh  output.log  pid  exit (exit code; present once finished)  started (unix s)
//   name  command  cwd  shell  sudo   (the last three: jobs started by WSM 0.3.2 and later)
// The job's end time is the modification time of `exit`.
//
// Everything here is plain text in, JSON text out, so it can be tested without a Mac: the scripts
// are zsh (run with /bin/zsh -f) and the parsers take their output.

#include "wsm/json.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace wsm::mcp_jobs {

using json::Value;

inline bool valid_id(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    for (char c : id)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') return false;
    return true;
}

// POSIX shell single-quoting.
inline std::string quote(const std::string& s) {
    std::string o = "'";
    for (char c : s) {
        if (c == '\'') o += "'\\''";
        else o += c;
    }
    return o + "'";
}

inline std::string b64_encode(const std::string& in) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    o.reserve((in.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8) | uint8_t(in[i + 2]);
        o += t[v >> 18]; o += t[(v >> 12) & 63]; o += t[(v >> 6) & 63]; o += t[v & 63];
    }
    if (i + 1 == in.size()) {
        const uint32_t v = uint8_t(in[i]) << 16;
        o += t[v >> 18]; o += t[(v >> 12) & 63]; o += "==";
    } else if (i + 2 == in.size()) {
        const uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8);
        o += t[v >> 18]; o += t[(v >> 12) & 63]; o += t[(v >> 6) & 63]; o += '=';
    }
    return o;
}

// Skips anything that isn't base64 (line breaks, padding).
inline std::string b64_decode(const std::string& in) {
    std::string o;
    uint32_t acc = 0;
    int bits = 0;
    for (unsigned char c : in) {
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else continue;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) { bits -= 8; o += static_cast<char>((acc >> bits) & 0xFF); }
    }
    return o;
}

// One command line that runs a zsh script with no startup files, whatever shell reads it (the
// persistent ssh session's zsh, or ssh's own command line). No quoting issues: it travels as base64.
inline std::string zsh_command(const std::string& script) {
    return "/bin/zsh -f -c \"$(printf %s " + b64_encode(script) + " | base64 -D)\"";
}

inline const char* kKillTree =
    "killtree() { local p=$1 s=${2:-TERM} c; for c in $(pgrep -P \"$p\" 2>/dev/null); do killtree \"$c\" \"$s\"; done; "
    "kill -\"$s\" \"$p\" 2>/dev/null; }\n";

// ------------------------------------------------------------------------------- the list

struct Job {
    std::string id, state = "lost";    // running | exited | lost
    bool has_exit = false;
    int exit_code = 0;
    long long started = 0, ended = 0, output_size = 0;
    bool has_meta = false;
    std::string name, command, cwd, shell;
    bool sudo = false;
};

// Lines:  N <mac time>
//         J <id> <running|exited|lost> <exit code>
//         M <id> <started> <sudo> <b64 name> <b64 cwd> <b64 shell> <b64 command>   (ids not in `known`)
//         S <id>/<output.log|exit> <size> <mtime>
inline std::string list_script(const std::set<std::string>& known) {
    std::string k = " ";
    for (const auto& id : known) k += id + " ";
    return "zmodload zsh/datetime; print -r -- \"N\t$EPOCHSECONDS\"\n"
           "cd ~/.wsm-mcp/jobs 2>/dev/null || exit 0\n"
           "known=" + quote(k) + "\n"
           "b() { [[ -f $1 ]] && base64 < $1 | tr -d '\\n'; }\n"
           "for j in *(N/); do\n"
           "  ec=; p=\n"
           "  if [[ -f $j/exit ]]; then st=exited; read -r ec < $j/exit\n"
           "  elif [[ -f $j/pid ]] && read -r p < $j/pid && [[ -n $p ]] && kill -0 $p 2>/dev/null; then st=running\n"
           "  else st=lost; fi\n"
           "  print -r -- \"J\t$j\t$st\t$ec\"\n"
           "  if [[ $known != *\" $j \"* ]]; then\n"
           "    s=; u=; [[ -f $j/started ]] && read -r s < $j/started; [[ -f $j/sudo ]] && read -r u < $j/sudo\n"
           "    print -r -- \"M\t$j\t$s\t$u\t$(b $j/name)\t$(b $j/cwd)\t$(b $j/shell)\t$(b $j/command)\"\n"
           "  fi\n"
           "done 2>/dev/null\n"
           "f=( */output.log(N) */exit(N) )\n"
           "(( $#f )) && stat -f 'S\t%N\t%z\t%m' -- $f 2>/dev/null\n"
           "true\n";
}

inline std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) { out.push_back(cur); cur.clear(); }
        else if (c != '\r') cur += c;
    }
    out.push_back(cur);
    return out;
}

// Applies a list script's output to `cache` (id -> job; metadata is kept from earlier runs).
// Returns the jobs that exist now, newest first; `mac_now` gets the Mac's clock.
inline std::vector<Job> parse_list(const std::string& out, std::map<std::string, Job>& cache, long long& mac_now) {
    std::vector<std::string> present;
    std::map<std::string, std::pair<long long, long long>> log_stat;   // id -> size, mtime
    std::map<std::string, long long> exit_mtime;
    for (const auto& line : split(out, '\n')) {
        const auto f = split(line, '\t');
        if (f.empty()) continue;
        if (f[0] == "N" && f.size() >= 2) {
            mac_now = std::atoll(f[1].c_str());
        } else if (f[0] == "J" && f.size() >= 4 && valid_id(f[1])) {
            Job& j = cache[f[1]];
            j.id = f[1];
            j.state = f[2] == "running" || f[2] == "exited" ? f[2] : "lost";
            j.has_exit = j.state == "exited" && !f[3].empty();
            j.exit_code = j.has_exit ? std::atoi(f[3].c_str()) : 0;
            present.push_back(f[1]);
        } else if (f[0] == "M" && f.size() >= 8 && valid_id(f[1])) {
            Job& j = cache[f[1]];
            j.id = f[1];
            j.has_meta = true;
            j.started = std::atoll(f[2].c_str());
            j.sudo = f[3] == "1";
            j.name = b64_decode(f[4]);
            j.cwd = b64_decode(f[5]);
            j.shell = b64_decode(f[6]);
            j.command = b64_decode(f[7]);
        } else if (f[0] == "S" && f.size() >= 4) {
            const auto slash = f[1].find('/');
            if (slash == std::string::npos) continue;
            const std::string id = f[1].substr(0, slash), file = f[1].substr(slash + 1);
            if (file == "output.log") log_stat[id] = {std::atoll(f[2].c_str()), std::atoll(f[3].c_str())};
            else if (file == "exit") exit_mtime[id] = std::atoll(f[3].c_str());
        }
    }
    std::vector<Job> jobs;
    std::set<std::string> seen;
    for (const auto& id : present) {
        if (!seen.insert(id).second) continue;
        Job& j = cache[id];
        const auto ls = log_stat.find(id);
        j.output_size = ls == log_stat.end() ? 0 : ls->second.first;
        const auto em = exit_mtime.find(id);
        j.ended = j.state == "exited" && em != exit_mtime.end() ? em->second : 0;
        jobs.push_back(j);
    }
    // Removed jobs leave the cache.
    for (auto it = cache.begin(); it != cache.end();) it = seen.count(it->first) ? std::next(it) : cache.erase(it);
    std::stable_sort(jobs.begin(), jobs.end(), [](const Job& a, const Job& b) {
        if (a.started != b.started) return a.started > b.started;
        return a.id > b.id;
    });
    return jobs;
}

inline Value job_json(const Job& j) {
    Value v = json::obj({{"id", j.id}, {"name", j.name}, {"state", j.state}});
    if (j.has_exit) v.set("exit_code", j.exit_code);
    v.set("started", j.started);
    if (j.ended) v.set("ended", j.ended);
    v.set("output_size", j.output_size);
    v.set("command", j.command);
    v.set("cwd", j.cwd);
    v.set("shell", j.shell.empty() ? std::string("zsh") : j.shell);
    v.set("sudo", j.sudo);
    return v;
}

// ------------------------------------------------------------------------------- output

// Lines: state ("running", "exited <code>", "lost" or "nojob"), size, offset; then the bytes.
// offset < 0: the last `max` bytes.
inline std::string output_script(const std::string& id, long long offset, long long max) {
    return "D=~/.wsm-mcp/jobs/" + id + "\n"
           "[[ -d $D ]] || { print nojob; exit 0; }\n"
           "size=$(stat -f %z $D/output.log 2>/dev/null); size=${size:-0}\n"
           "if [[ -f $D/exit ]]; then read -r ec < $D/exit; st=\"exited $ec\"\n"
           "elif [[ -f $D/pid ]] && read -r p < $D/pid && [[ -n $p ]] && kill -0 $p 2>/dev/null; then st=running\n"
           "else st=lost; fi\n"
           "max=" + std::to_string(max) + "\n" +
           (offset >= 0 ? "off=" + std::to_string(offset) + "\n" : "off=$(( size > max ? size - max : 0 ))\n") +
           "(( off > size )) && off=$size\n"
           "print -r -- $st; print -r -- $size; print -r -- $off\n"
           "tail -c +$((off+1)) $D/output.log 2>/dev/null | head -c $max\n";
}

// Bytes at the end of `s` that begin a UTF-8 character but don't finish it (0 when none).
inline size_t incomplete_utf8_tail(const std::string& s) {
    const size_t n = s.size();
    for (size_t back = 1; back <= 3 && back <= n; ++back) {
        const auto c = static_cast<unsigned char>(s[n - back]);
        if ((c & 0xC0) == 0x80) continue;                  // a continuation byte: keep looking
        const size_t len = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        return len > back ? back : 0;
    }
    return 0;
}

// The output script's answer as JSON: { ok, id, state, exit_code?, output_size, offset, next_offset,
// output }. A character cut in half at the end waits for the next read, unless nothing more is coming.
inline Value parse_output(const std::string& id, const std::string& out, int& status) {
    size_t p = 0;
    auto next = [&] {
        const auto nl = out.find('\n', p);
        std::string line = out.substr(p, nl == std::string::npos ? std::string::npos : nl - p);
        p = nl == std::string::npos ? out.size() : nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        return line;
    };
    const std::string st = next();
    if (st == "nojob") { status = 404; return json::obj({{"ok", false}, {"error", "No such job: " + id}}); }
    if (st.empty()) { status = 502; return json::obj({{"ok", false}, {"error", "macOS gave no answer"}}); }
    const long long size = std::atoll(next().c_str());
    const long long off = std::atoll(next().c_str());
    std::string data = out.substr(p);
    const std::string state = st.rfind("exited", 0) == 0 ? "exited" : st == "running" ? "running" : "lost";
    if (off + static_cast<long long>(data.size()) < size || state == "running")
        data.resize(data.size() - incomplete_utf8_tail(data));
    status = 200;
    Value v = json::obj({{"ok", true}, {"id", id}, {"state", state}});
    if (state == "exited" && st.size() > 7) v.set("exit_code", std::atoi(st.c_str() + 7));
    v.set("output_size", size);
    v.set("offset", off);
    v.set("next_offset", off + static_cast<long long>(data.size()));
    v.set("output", json::sanitize_utf8(data));
    return v;
}

// ------------------------------------------------------------------------------- control

inline bool valid_signal(std::string& sig) {
    for (auto& c : sig) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (sig.rfind("SIG", 0) == 0) sig = sig.substr(3);
    if (sig.empty()) sig = "TERM";
    return sig == "TERM" || sig == "INT" || sig == "KILL" || sig == "HUP" || sig == "QUIT" || sig == "USR1" || sig == "USR2";
}

// Signals the job's command (the children of its runner shell), waits up to 5 s for it to end and,
// with force, kills what is left. Prints "already" or "stopped".
inline std::string stop_script(const std::string& id, const std::string& sig, bool force) {
    return std::string(kKillTree) +
           "D=~/.wsm-mcp/jobs/" + id + "; [ -d \"$D\" ] || { echo nojob; exit 0; }\n"
           "p=$(cat \"$D/pid\" 2>/dev/null); [ -f \"$D/exit\" ] && { echo already; exit 0; }\n"
           "for c in $(pgrep -P $p); do killtree $c " + sig + "; done\n"
           "for i in 1 2 3 4 5 6 7 8 9 10; do [ -f \"$D/exit\" ] && break; sleep 0.5; done\n" +
           (sig == "KILL" || !force ? std::string()
                                    : "[ -f \"$D/exit\" ] || { for c in $(pgrep -P $p); do killtree $c KILL; done; sleep 1; }\n") +
           "echo stopped\n";
}

// id "finished": every job that isn't running. Prints "removed <n>", "running" or "nojob".
inline std::string remove_script(const std::string& id) {
    if (id == "finished")
        return "cd ~/.wsm-mcp/jobs 2>/dev/null || { echo 'removed 0'; exit 0; }; n=0\n"
               "for j in *(N/); do [[ -f $j/exit ]] || ! { [[ -f $j/pid ]] && kill -0 $(<$j/pid) 2>/dev/null; } || continue\n"
               "  rm -rf -- $j && n=$((n+1)); done; print -r -- \"removed $n\"\n";
    return "D=~/.wsm-mcp/jobs/" + id + "; [[ -d $D ]] || { echo nojob; exit 0; }\n"
           "[[ -f $D/exit ]] || ! { [[ -f $D/pid ]] && kill -0 $(<$D/pid) 2>/dev/null; } || { echo running; exit 0; }\n"
           "rm -rf -- $D && echo 'removed 1'\n";
}

// ------------------------------------------------------------------------------- the service side

// Serves the Jobs views. `run` executes a zsh_command() in macOS (exit code, stdout), within the
// timeout. Reading is cheap and never wakes macOS: when it isn't running, the last list is
// returned with live=false. Thread-safe; one list refresh runs at a time and others share it.
class Monitor {
public:
    using Runner = std::function<int(const std::string& command, std::string& out, uint32_t timeout_ms)>;

    // quick: for reads (a persistent session); slow: for stop (may take seconds).
    Monitor(Runner quick, Runner slow) : quick_(std::move(quick)), slow_(std::move(slow)) {}

    // GET /api/mcp/jobs
    std::string list(bool available, const std::string& runtime_state) {
        const auto now = steady_ms();
        bool refresh = false;
        {
            std::lock_guard<std::mutex> l(mu_);
            refresh = available && !refreshing_ && now - fetched_ms_ >= 800;
            if (refresh) refreshing_ = true;
        }
        std::string err;
        if (refresh) {
            std::set<std::string> known;
            {
                std::lock_guard<std::mutex> l(mu_);
                for (const auto& [id, j] : cache_) if (j.has_meta) known.insert(id);
            }
            std::string out;
            const int rc = quick_(zsh_command(list_script(known)), out, 10000);
            std::lock_guard<std::mutex> l(mu_);
            refreshing_ = false;
            if (rc == 0) {
                long long mac_now = 0;
                jobs_ = parse_list(out, cache_, mac_now);
                mac_now_ = mac_now;
                fetched_ms_ = steady_ms();
                fetched_unix_ms_ = unix_ms();
                loaded_ = true;
            } else {
                err = "Couldn't read the jobs from macOS.";
            }
        }
        std::lock_guard<std::mutex> l(mu_);
        Value list = Value::array();
        int running = 0;
        for (const auto& j : jobs_) {
            list.push(job_json(j));
            if (j.state == "running") ++running;
        }
        Value v = json::obj({{"ok", true}, {"live", available && loaded_ && err.empty()}, {"loaded", loaded_},
                             {"runtime", runtime_state}, {"mac_now", mac_now_}, {"fetched", fetched_unix_ms_},
                             {"running", running}, {"jobs", list}});
        if (!err.empty()) v.set("error", err);
        return v.dump();
    }

    // GET /api/mcp/jobs/output?id=&offset=&max=
    std::string output(bool available, const std::string& id, long long offset, long long max, int& status) {
        if (!valid_id(id)) { status = 400; return json::obj({{"ok", false}, {"error", "Invalid job id"}}).dump(); }
        if (!available) {
            status = 503;
            return json::obj({{"ok", false}, {"asleep", true}, {"error", "macOS isn't running, so the output can't be read."}}).dump();
        }
        if (reads_.fetch_add(1) >= 4) {   // a slow Mac: don't pile up readers
            reads_.fetch_sub(1);
            status = 429;
            return json::obj({{"ok", false}, {"error", "Busy; try again"}}).dump();
        }
        std::string out;
        // Up to 512 KB a read: the persistent session scans its whole buffer for the end marker.
        max = std::clamp<long long>(max, 1024, 512 * 1024);
        const int rc = quick_(zsh_command(output_script(id, offset, max)), out, 15000);
        reads_.fetch_sub(1);
        if (rc != 0) { status = 502; return json::obj({{"ok", false}, {"error", "Couldn't read the output from macOS."}}).dump(); }
        return parse_output(id, out, status).dump();
    }

    // POST /api/mcp/jobs/stop  { id, signal?, force? }
    std::string stop(bool available, const std::string& id, std::string sig, bool force, int& status) {
        if (!valid_id(id)) { status = 400; return json::obj({{"ok", false}, {"error", "Invalid job id"}}).dump(); }
        if (!valid_signal(sig)) { status = 400; return json::obj({{"ok", false}, {"error", "Unknown signal"}}).dump(); }
        if (!available) { status = 503; return json::obj({{"ok", false}, {"error", "macOS isn't running."}}).dump(); }
        std::string out;
        const int rc = slow_(zsh_command(stop_script(id, sig, force)), out, 30000);
        const std::string r = trimmed(out);
        invalidate();
        if (r == "nojob") { status = 404; return json::obj({{"ok", false}, {"error", "No such job: " + id}}).dump(); }
        if (rc != 0 || (r != "stopped" && r != "already")) {
            status = 502;
            return json::obj({{"ok", false}, {"error", "Couldn't signal the job."}}).dump();
        }
        status = 200;
        return json::obj({{"ok", true}, {"result", r}}).dump();
    }

    // POST /api/mcp/jobs/remove  { id }  (id "finished": all that aren't running)
    std::string remove(bool available, const std::string& id, int& status) {
        if (id != "finished" && !valid_id(id)) { status = 400; return json::obj({{"ok", false}, {"error", "Invalid job id"}}).dump(); }
        if (!available) { status = 503; return json::obj({{"ok", false}, {"error", "macOS isn't running."}}).dump(); }
        std::string out;
        const int rc = quick_(zsh_command(remove_script(id)), out, 30000);
        const std::string r = trimmed(out);
        invalidate();
        if (r == "nojob") { status = 404; return json::obj({{"ok", false}, {"error", "No such job: " + id}}).dump(); }
        if (r == "running") { status = 409; return json::obj({{"ok", false}, {"error", "The job is still running; stop it first."}}).dump(); }
        if (rc != 0 || r.rfind("removed ", 0) != 0) { status = 502; return json::obj({{"ok", false}, {"error", "Couldn't remove."}}).dump(); }
        status = 200;
        return json::obj({{"ok", true}, {"removed", std::atoi(r.c_str() + 8)}}).dump();
    }

private:
    static long long steady_ms() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    static long long unix_ms() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }
    static std::string trimmed(const std::string& s) {
        size_t a = 0, b = s.size();
        while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
        while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
        return s.substr(a, b - a);
    }
    void invalidate() { std::lock_guard<std::mutex> l(mu_); fetched_ms_ = 0; }

    Runner quick_, slow_;
    std::mutex mu_;
    std::map<std::string, Job> cache_;
    std::vector<Job> jobs_;
    bool refreshing_ = false, loaded_ = false;
    long long fetched_ms_ = 0, fetched_unix_ms_ = 0, mac_now_ = 0;
    std::atomic<int> reads_{0};
};

} // namespace wsm::mcp_jobs
