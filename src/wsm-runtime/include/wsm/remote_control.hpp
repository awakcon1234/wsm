#pragma once
// wsmd's side of `wsm remote`: start, stop and report the remote-access server for the
// manager's Remote view (GET/POST /api/remote/*). The server itself is wsm.exe (remote_server.cpp);
// the two share <root>\runtime\config\remote-{token,state.json,autostart}.

#include <winsock2.h>  // before windows.h (remote_server.hpp)
#include <ws2tcpip.h>
#include <windows.h>

#include "wsm/remote_server.hpp"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>

namespace wsm::remote::control {

// ------------------------------------------------------------------ tiny tolerant JSON readers
// (the state file and the manager's request bodies are flat objects)

inline size_t value_at(const std::string& j, const std::string& key) {
    const std::string needle = "\"" + key + "\"";
    size_t k = j.find(needle);
    if (k == std::string::npos) return k;
    k += needle.size();
    while (k < j.size() && std::isspace(static_cast<unsigned char>(j[k]))) ++k;
    if (k >= j.size() || j[k] != ':') return std::string::npos;
    ++k;
    while (k < j.size() && std::isspace(static_cast<unsigned char>(j[k]))) ++k;
    return k < j.size() ? k : std::string::npos;
}

inline long long num(const std::string& j, const std::string& key, long long fallback = 0) {
    size_t k = value_at(j, key);
    if (k == std::string::npos) return fallback;
    if (j[k] == '"') ++k;  // "port":"17430" from a form field
    if (j[k] != '-' && !std::isdigit(static_cast<unsigned char>(j[k]))) return fallback;
    return std::strtoll(j.c_str() + k, nullptr, 10);
}

inline std::string str(const std::string& j, const std::string& key) {
    size_t k = value_at(j, key);
    if (k == std::string::npos || j[k] != '"') return {};
    std::string o;
    for (++k; k < j.size() && j[k] != '"'; ++k) {
        if (j[k] == '\\' && k + 1 < j.size()) ++k;
        o += j[k];
    }
    return o;
}

inline bool boolean(const std::string& j, const std::string& key, bool fallback = false) {
    size_t k = value_at(j, key);
    if (k == std::string::npos) return fallback;
    return j.compare(k, 4, "true") == 0;
}

// The raw text of an array value ("[...]"), or "[]".
inline std::string raw_array(const std::string& j, const std::string& key) {
    size_t k = value_at(j, key);
    if (k == std::string::npos || j[k] != '[') return "[]";
    size_t e = j.find(']', k);
    return e == std::string::npos ? "[]" : j.substr(k, e - k + 1);
}

inline std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (static_cast<unsigned char>(c) < 0x20) o += ' ';
        else o += c;
    }
    return o;
}

inline std::string read_all(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// ------------------------------------------------------------------ the running server

struct State {
    bool running = false;
    DWORD pid = 0;
    std::string bind = "127.0.0.1";
    int port = kDefaultPort;
    int clients = 0;
    std::string urls = "[]";  // JSON array text
    bool tls = false;         // the port also serves https:// (same addresses)
    std::string https_urls = "[]";
};

// True when pid is a live wsm.exe (the state file can outlive a crash, and pids get reused).
inline bool is_server_process(DWORD pid) {
    if (!pid) return false;
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    if (alive) {
        wchar_t img[MAX_PATH * 2] = {};
        DWORD n = MAX_PATH * 2;
        alive = QueryFullProcessImageNameW(h, 0, img, &n) &&
                _wcsicmp(std::filesystem::path(img).filename().c_str(), L"wsm.exe") == 0;
    }
    CloseHandle(h);
    return alive;
}

inline State read_state(const std::string& root) {
    State s;
    const std::string j = read_all(state_path(root));
    if (j.empty()) return s;
    s.pid = static_cast<DWORD>(num(j, "pid"));
    s.running = is_server_process(s.pid);
    if (!s.running) return s;
    const std::string b = str(j, "bind");
    if (!b.empty()) s.bind = b;
    s.port = static_cast<int>(num(j, "port", kDefaultPort));
    s.clients = static_cast<int>(num(j, "clients"));
    s.urls = raw_array(j, "urls");
    s.tls = boolean(j, "tls");
    s.https_urls = raw_array(j, "https_urls");
    return s;
}

// Autostart file: "<bind> <port>" (present = start with wsmd).
inline bool autostart_enabled(const std::string& root) { return std::filesystem::exists(autostart_path(root)); }

inline void autostart_settings(const std::string& root, std::string& bind, int& port) {
    std::ifstream f(autostart_path(root));
    std::string b; int p = 0;
    if (f >> b >> p && (b == "127.0.0.1" || b == "0.0.0.0") && p > 0 && p < 65536) { bind = b; port = p; }
}

// urls = [local, lan...]: everything after the first entry.
inline std::string after_first(const std::string& list) {
    const size_t comma = list.find(',');
    return comma == std::string::npos ? "[]" : "[" + list.substr(comma + 1);
}

inline std::string status_json(const std::string& root) {
    const State s = read_state(root);
    std::string local = "http://127.0.0.1:" + std::to_string(s.port) + "/";
    std::string lan = "[]", https_lan = "[]";
    if (s.running && s.bind == "0.0.0.0") {
        lan = after_first(s.urls);
        if (s.tls) https_lan = after_first(s.https_urls);
    } else if (s.running) {
        local = "http://" + s.bind + ":" + std::to_string(s.port) + "/";
    }
    // https:// on the same address and port (the server tells the two apart by the first byte).
    const bool tls = s.running && s.tls;
    const std::string https_local = tls ? "https://" + local.substr(7) : std::string();
    std::string bind = s.bind; int port = s.port;
    if (!s.running && autostart_enabled(root)) {
        autostart_settings(root, bind, port);
        local = "http://127.0.0.1:" + std::to_string(port) + "/";
    }
    std::ostringstream o;
    o << "{\"running\":" << (s.running ? "true" : "false")
      << ",\"pid\":" << (s.running ? s.pid : 0)
      << ",\"bind\":\"" << esc(bind) << "\",\"port\":" << port
      << ",\"url\":\"" << esc(local) << "\",\"lan_urls\":" << lan
      << ",\"tls\":" << (tls ? "true" : "false")
      << ",\"https_url\":\"" << esc(https_local) << "\",\"https_lan_urls\":" << https_lan
      << ",\"clients\":" << (s.running ? s.clients : 0)
      << ",\"autostart\":" << (autostart_enabled(root) ? "true" : "false") << "}";
    return o.str();
}

// POST /api/shutdown to the server (accepted from this PC with the token), then make sure.
inline bool stop(const std::string& root) {
    State s = read_state(root);
    if (!s.running) { std::error_code ec; std::filesystem::remove(state_path(root), ec); return true; }
    const std::string token = load_or_create_token(root);
    WSADATA d{}; WSAStartup(MAKEWORD(2, 2), &d);
    SOCKET sk = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sk != INVALID_SOCKET) {
        DWORD to = 3000;
        setsockopt(sk, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(static_cast<u_short>(s.port));
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (connect(sk, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
            const std::string req = "POST /api/shutdown HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Bearer " + token +
                                    "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send(sk, req.data(), static_cast<int>(req.size()), 0);
            char buf[512];
            while (recv(sk, buf, sizeof(buf), 0) > 0) {}
        }
        closesocket(sk);
    }
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, s.pid);
    if (h) {
        if (WaitForSingleObject(h, 3000) == WAIT_TIMEOUT) {
            TerminateProcess(h, 1);
            WaitForSingleObject(h, 3000);
        }
        CloseHandle(h);
    }
    std::error_code ec;
    std::filesystem::remove(state_path(root), ec);
    return !is_server_process(s.pid);
}

// Starts `wsm.exe remote` (from wsmd's folder) hidden, and waits until it is serving.
// Its console output goes to <root>\runtime\logs\remote.log.
inline bool start(const std::string& root, const std::string& bind, int port, std::string& err) {
    if (bind != "127.0.0.1" && bind != "0.0.0.0") { err = "bind must be 127.0.0.1 or 0.0.0.0"; return false; }
    if (port <= 0 || port > 65535) { err = "bad port"; return false; }
    State cur = read_state(root);
    if (cur.running) {
        if (cur.bind == bind && cur.port == port) return true;
        stop(root);
    }
    load_or_create_token(root);  // so the manager can show it before the first visit

    wchar_t self[32768] = {};
    GetModuleFileNameW(nullptr, self, 32768);
    const auto dir = std::filesystem::path(self).parent_path();
    const auto exe = dir / L"wsm.exe";
    if (!std::filesystem::exists(exe)) { err = "wsm.exe is missing next to wsmd.exe"; return false; }

    std::error_code ec;
    const auto log_dir = std::filesystem::path(root) / "runtime" / "logs";
    std::filesystem::create_directories(log_dir, ec);
    const auto log = log_dir / "remote.log";
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE out = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

    std::wstring cmd = L"\"" + exe.wstring() + L"\" remote --bind " + std::wstring(bind.begin(), bind.end()) +
                       L" --port " + std::to_wstring(port);
    // The child must use this WSM root (a dev build's wsm.exe would otherwise pick its own tree).
    SetEnvironmentVariableA("WSM_ROOT", root.c_str());
    // Only the log handle is inherited: wsmd's sockets are inheritable too, and a child holding
    // its listening socket would keep port 17421 busy after wsmd exits.
    STARTUPINFOEXW si{}; si.StartupInfo.cb = sizeof(si);
    const bool have_log = out != INVALID_HANDLE_VALUE;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = have_log ? out : nullptr;
    si.StartupInfo.hStdError = si.StartupInfo.hStdOutput;
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::string attr_buf(attr_size, '\0');
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    bool attrs_ok = have_log && InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) &&
                    UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &out, sizeof(out), nullptr, nullptr);
    if (attrs_ok) si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, attrs_ok ? TRUE : FALSE,
                                   CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | (attrs_ok ? EXTENDED_STARTUPINFO_PRESENT : 0),
                                   nullptr, dir.c_str(), &si.StartupInfo, &pi);
    if (attrs_ok) DeleteProcThreadAttributeList(attrs);
    if (have_log) CloseHandle(out);
    if (!ok) { err = "could not start wsm.exe (error " + std::to_string(GetLastError()) + ")"; return false; }
    CloseHandle(pi.hThread);

    bool up = false;
    for (int i = 0; i < 100 && !up; ++i) {  // up to 10 s
        if (WaitForSingleObject(pi.hProcess, 100) == WAIT_OBJECT_0) break;
        const State s = read_state(root);
        up = s.running && s.pid == pi.dwProcessId;
    }
    if (!up) {
        DWORD code = STILL_ACTIVE;
        GetExitCodeProcess(pi.hProcess, &code);
        if (code == STILL_ACTIVE) TerminateProcess(pi.hProcess, 1);
        std::string why = read_all(log.string());
        while (!why.empty() && (why.back() == '\n' || why.back() == '\r')) why.pop_back();
        const size_t nl = why.find_last_of('\n');
        if (nl != std::string::npos) why = why.substr(nl + 1);
        if (why.rfind("wsm remote: ", 0) == 0) why = why.substr(12);
        err = why.empty() ? "the remote server did not start" : why;
    }
    CloseHandle(pi.hProcess);
    return up;
}

// New token; a running server caches it, so it is restarted with the same address.
inline bool rotate_token(const std::string& root, std::string& token, std::string& err) {
    const State s = read_state(root);
    if (s.running) stop(root);
    token = new_token();
    if (!save_token(root, token)) { err = "could not save the token"; return false; }
    if (s.running) return start(root, s.bind, s.port, err);
    return true;
}

inline bool set_autostart(const std::string& root, bool enabled, const std::string& bind, int port) {
    std::error_code ec;
    if (!enabled) { std::filesystem::remove(autostart_path(root), ec); return !ec; }
    std::filesystem::create_directories(std::filesystem::path(autostart_path(root)).parent_path(), ec);
    std::ofstream f(autostart_path(root), std::ios::trunc);
    f << bind << " " << port << "\n";
    return static_cast<bool>(f);
}

// At wsmd launch.
inline void autostart(const std::string& root) {
    if (!autostart_enabled(root) || read_state(root).running) return;
    std::string bind = "127.0.0.1"; int port = kDefaultPort;
    autostart_settings(root, bind, port);
    std::string err;
    start(root, bind, port, err);
}

// ------------------------------------------------------------------ HTTP (wsmd's router)
// Returns false when the path is not a /api/remote endpoint. Calls serialize on one mutex:
// start/stop/rotate must not interleave.
inline bool handle(const std::string& root, const std::string& method, const std::string& path,
                   const std::string& body, int& status, std::string& json) {
    if (path.rfind("/api/remote/", 0) != 0) return false;
    static std::mutex mu;
    std::lock_guard<std::mutex> lock(mu);
    status = 200;
    std::string err;
    if (method == "GET" && path == "/api/remote/status") {
        json = status_json(root);
    } else if (method == "POST" && path == "/api/remote/start") {
        State s = read_state(root);
        std::string bind = str(body, "bind");
        if (bind.empty()) bind = s.running ? s.bind : "127.0.0.1";
        const int port = static_cast<int>(num(body, "port", s.running ? s.port : kDefaultPort));
        const bool ok = start(root, bind, port, err);
        if (ok && autostart_enabled(root)) set_autostart(root, true, bind, port);
        json = ok ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"" + esc(err) + "\"}";
        if (!ok) status = 500;
    } else if (method == "POST" && path == "/api/remote/stop") {
        const bool ok = stop(root);
        json = ok ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"the server did not stop\"}";
        if (!ok) status = 500;
    } else if (method == "GET" && path == "/api/remote/token") {
        json = "{\"token\":\"" + esc(load_or_create_token(root)) + "\"}";
    } else if (method == "POST" && path == "/api/remote/token/rotate") {
        std::string token;
        const bool ok = rotate_token(root, token, err);
        json = "{\"ok\":" + std::string(ok ? "true" : "false") + ",\"token\":\"" + esc(token) + "\"" +
               (ok ? "" : ",\"error\":\"" + esc(err) + "\"") + "}";
        if (!ok) status = 500;
    } else if (method == "POST" && path == "/api/remote/autostart") {
        const State s = read_state(root);
        std::string bind = s.running ? s.bind : "127.0.0.1"; int port = s.running ? s.port : kDefaultPort;
        if (!s.running) autostart_settings(root, bind, port);
        const std::string b = str(body, "bind");
        if (b == "127.0.0.1" || b == "0.0.0.0") bind = b;
        port = static_cast<int>(num(body, "port", port));
        const bool ok = set_autostart(root, boolean(body, "enabled"), bind, port);
        json = ok ? "{\"ok\":true}" : "{\"ok\":false}";
        if (!ok) status = 500;
    } else {
        status = 404;
        json = "{\"ok\":false,\"error\":\"No such endpoint\"}";
    }
    return true;
}

} // namespace wsm::remote::control
