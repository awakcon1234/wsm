#pragma once
// A minimal client for wsmd's local HTTP API (127.0.0.1:17421), for console tools.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <filesystem>
#include <string>

namespace wsm::daemon {

constexpr unsigned short kPort = 17421;

inline bool winsock_ready() {
    static const bool ok = [] { WSADATA d{}; return WSAStartup(MAKEWORD(2, 2), &d) == 0; }();
    return ok;
}

inline SOCKET connect_wsmd() {
    if (!winsock_ready()) return INVALID_SOCKET;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return s;
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(kPort);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { closesocket(s); return INVALID_SOCKET; }
    return s;
}

inline bool service_running() {
    SOCKET s = connect_wsmd();
    if (s == INVALID_SOCKET) return false;
    closesocket(s);
    return true;
}

// Starts wsmd.exe from this executable's folder when it isn't running (as wsmlaunch does).
inline bool ensure_service() {
    if (service_running()) return true;
    wchar_t exe[32768]{};
    GetModuleFileNameW(nullptr, exe, 32768);
    const auto dir = std::filesystem::path(exe).parent_path();
    const auto wsmd = dir / L"wsmd.exe";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(wsmd.c_str(), nullptr, nullptr, nullptr, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS,
                        nullptr, dir.c_str(), &si, &pi)) return false;
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    for (int i = 0; i < 150; ++i) {
        Sleep(100);
        if (service_running()) return true;
    }
    return false;
}

struct Response {
    bool reached = false;   // false: wsmd unreachable or no reply within the timeout
    int status = 0;
    std::string body;
};

inline Response request(const std::string& method, const std::string& path, const std::string& body,
                        DWORD timeout_ms) {
    Response r;
    SOCKET s = connect_wsmd();
    if (s == INVALID_SOCKET) return r;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
    std::string req = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n";
    if (method == "POST")
        req += "Content-Type: text/plain\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    req += "\r\n" + body;
    send(s, req.data(), static_cast<int>(req.size()), 0);
    std::string resp;
    char buf[4096];
    int n;
    while ((n = recv(s, buf, sizeof(buf), 0)) > 0) resp.append(buf, n);
    closesocket(s);
    if (resp.rfind("HTTP/", 0) != 0) return r;
    r.reached = true;
    const auto sp = resp.find(' ');
    if (sp != std::string::npos) r.status = std::atoi(resp.c_str() + sp + 1);
    const auto p = resp.find("\r\n\r\n");
    r.body = p == std::string::npos ? std::string{} : resp.substr(p + 4);
    return r;
}

inline Response get(const std::string& path, DWORD timeout_ms = 30000) { return request("GET", path, {}, timeout_ms); }
inline Response post(const std::string& path, const std::string& body = {}, DWORD timeout_ms = 30000) {
    return request("POST", path, body, timeout_ms);
}

} // namespace wsm::daemon
