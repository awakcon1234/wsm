#include "wsm/updater.hpp"
#include "wsm/version.hpp"
#include "wsm/paths.hpp"

#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;

namespace wsm::runtime {
namespace {

constexpr const wchar_t* kHost = L"api.github.com";
#ifndef WSM_UPDATE_REPO
#define WSM_UPDATE_REPO "awakcon1234/wsm"
#endif
#define WSM_WIDE2(x) L##x
#define WSM_WIDE(x) WSM_WIDE2(x)
constexpr const wchar_t* kLatestPath = L"/repos/" WSM_WIDE(WSM_UPDATE_REPO) L"/releases/latest";
constexpr const char* kWingetId = "awakcon1234.WSM";

int64_t unix_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string jesc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (static_cast<unsigned char>(c) >= 0x20) o += c;
    }
    return o;
}

// HTTPS GET with redirects (release assets redirect to GitHub's object storage). Writes the
// body to `file` when given, else returns it in `body`. Only https URLs are followed.
bool https_get(const std::wstring& url, std::string* body, const std::wstring& file, uint64_t max_bytes, std::string& error) {
    URL_COMPONENTS uc{}; uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {}, path[4096] = {};
    uc.lpszHostName = host; uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 4095;
    wchar_t extra[2048] = {};
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 2047;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) { error = "Bad update address."; return false; }
    HINTERNET session = WinHttpOpen(L"WSM-Updater", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) { error = "Windows' HTTP client isn't available."; return false; }
    WinHttpSetTimeouts(session, 10000, 15000, 30000, 60000);
    HINTERNET connect = WinHttpConnect(session, host, uc.nPort, 0);
    std::wstring object = std::wstring(path) + extra;
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", object.c_str(), nullptr, WINHTTP_NO_REFERER,
                                                     WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    bool ok = false;
    if (request) {
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
        const wchar_t* headers = L"Accept: application/vnd.github+json, application/octet-stream\r\n";
        if (WinHttpSendRequest(request, headers, static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(request, nullptr)) {
            DWORD status = 0, len = sizeof(status);
            WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                &status, &len, WINHTTP_NO_HEADER_INDEX);
            if (status == 200) {
                std::ofstream out;
                if (!file.empty()) out.open(fs::path(file), std::ios::binary | std::ios::trunc);
                uint64_t total = 0;
                ok = file.empty() || static_cast<bool>(out);
                for (DWORD avail = 0; ok && WinHttpQueryDataAvailable(request, &avail) && avail;) {
                    std::vector<char> buf(avail);
                    DWORD got = 0;
                    if (!WinHttpReadData(request, buf.data(), avail, &got)) { ok = false; break; }
                    total += got;
                    if (total > max_bytes) { ok = false; error = "The update is larger than expected."; break; }
                    if (file.empty()) body->append(buf.data(), got);
                    else out.write(buf.data(), got);
                }
                if (!file.empty()) { out.close(); ok = ok && static_cast<bool>(out); }
                if (!ok && error.empty()) error = "The download was interrupted.";
            } else {
                error = status == 404 ? "No WSM release was found." : "GitHub answered with HTTP " + std::to_string(status) + ".";
            }
        } else {
            error = "WSM couldn't reach GitHub. Check the internet connection.";
        }
    } else {
        error = "WSM couldn't reach GitHub.";
    }
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return ok;
}

std::string json_string_after(const std::string& json, const std::string& key, size_t from = 0, size_t* at = nullptr) {
    const std::string k = "\"" + key + "\"";
    size_t p = json.find(k, from);
    if (p == std::string::npos) return {};
    p = json.find(':', p + k.size());
    if (p == std::string::npos) return {};
    p = json.find('"', p);
    if (p == std::string::npos) return {};
    const size_t e = json.find('"', p + 1);
    if (e == std::string::npos) return {};
    if (at) *at = p;
    return json.substr(p + 1, e - p - 1);
}

bool sha256_file(const fs::path& file, std::string& hex) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return false;
    bool ok = BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0;
    std::ifstream in(file, std::ios::binary);
    std::vector<char> buf(1 << 20);
    while (ok && in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto n = in.gcount();
        if (n > 0) ok = BCryptHashData(hash, reinterpret_cast<PUCHAR>(buf.data()), static_cast<ULONG>(n), 0) == 0;
    }
    unsigned char digest[32] = {};
    ok = ok && BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0;
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok) return false;
    char h[65] = {};
    for (int i = 0; i < 32; ++i) snprintf(h + i * 2, 3, "%02x", digest[i]);
    hex = h;
    return true;
}

int run_capture(const std::wstring& cmdline, std::string& out, DWORD timeout_ms) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr; si.hStdError = wr; si.hStdInput = nullptr;
    PROCESS_INFORMATION pi{};
    std::wstring cl = cmdline;
    if (!CreateProcessW(nullptr, cl.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(rd); CloseHandle(wr); return -1;
    }
    CloseHandle(wr);
    const auto deadline = GetTickCount64() + timeout_ms;
    char buf[4096]; DWORD n = 0, avail = 0;
    for (;;) {
        while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail && ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n)
            if (out.size() < (1 << 20)) out.append(buf, n);
        if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) break;
        if (GetTickCount64() > deadline) { TerminateProcess(pi.hProcess, 1); break; }
    }
    while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail && ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n) out.append(buf, n);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(rd); CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

// A process that outlives wsmd: no handle inheritance, outside wsmd's job, no console window.
bool launch_detached(const std::wstring& cmdline) {
    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::wstring cl = cmdline;
    BOOL ok = CreateProcessW(nullptr, cl.data(), nullptr, nullptr, FALSE,
                             CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &si, &pi);
    if (!ok) ok = CreateProcessW(nullptr, cl.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP,
                                 nullptr, nullptr, &si, &pi);
    if (!ok) return false;
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return true;
}

std::wstring system_cmd() {
    wchar_t dir[MAX_PATH] = {};
    GetSystemDirectoryW(dir, MAX_PATH);
    return std::wstring(dir) + L"\\cmd.exe";
}

} // namespace

int compare_versions(const std::string& a, const std::string& b) {
    auto parts = [](const std::string& v) {
        std::vector<long> out;
        long cur = -1;
        for (char c : v) {
            if (c >= '0' && c <= '9') cur = (cur < 0 ? 0 : cur) * 10 + (c - '0');
            else if (c == '.' || c == '-' || c == '+') { if (cur >= 0) out.push_back(cur); cur = -1; if (c != '.') break; }
        }
        if (cur >= 0) out.push_back(cur);
        return out;
    };
    auto x = parts(a), y = parts(b);
    for (size_t i = 0; i < std::max(x.size(), y.size()); ++i) {
        const long p = i < x.size() ? x[i] : 0, q = i < y.size() ? y[i] : 0;
        if (p != q) return p < q ? -1 : 1;
    }
    return 0;
}

Updater::Updater(std::string wsm_root) : root_(std::move(wsm_root)) {
    st_.current = kWsmVersion;
    std::error_code ec;
    st_.automatic = fs::exists(root_ + "\\runtime\\config\\auto-update", ec);
    std::ifstream last(root_ + "\\runtime\\config\\update-checked");
    last >> st_.checked_at;
}

Updater::~Updater() {
    if (worker_.joinable()) worker_.join();
}

UpdateState Updater::state() const {
    std::lock_guard<std::mutex> l(mu_);
    return st_;
}

std::string Updater::state_json() const {
    const UpdateState s = state();
    std::ostringstream o;
    o << "{\"current\":\"" << jesc(s.current) << "\",\"latest\":\"" << jesc(s.latest) << "\",\"available\":"
      << (s.available ? "true" : "false") << ",\"checking\":" << (s.checking ? "true" : "false")
      << ",\"installing\":" << (s.installing ? "true" : "false") << ",\"automatic\":" << (s.automatic ? "true" : "false")
      << ",\"winget\":" << (s.winget ? "true" : "false") << ",\"checked_at\":" << s.checked_at
      << ",\"error\":\"" << jesc(s.error) << "\"}";
    return o.str();
}

void Updater::set_automatic(bool on) {
    std::error_code ec;
    const std::string marker = root_ + "\\runtime\\config\\auto-update";
    if (on) { fs::create_directories(root_ + "\\runtime\\config", ec); std::ofstream(marker) << "on\n"; }
    else fs::remove(marker, ec);
    std::lock_guard<std::mutex> l(mu_);
    st_.automatic = on;
}

bool Updater::detect_winget() const {
    std::string out;
    const int rc = run_capture(L"winget list --id " + widen(kWingetId) + L" -e --accept-source-agreements --disable-interactivity", out, 60000);
    return rc == 0 && out.find(kWingetId) != std::string::npos;
}

void Updater::check_async() {
    if (busy_.exchange(true)) return;
    if (worker_.joinable()) worker_.join();
    { std::lock_guard<std::mutex> l(mu_); st_.checking = true; st_.error.clear(); }
    worker_ = std::thread([this] { check_now(); busy_ = false; });
}

void Updater::check_now() {
    std::string body, error;
    const bool got = https_get(std::wstring(L"https://") + kHost + kLatestPath, &body, L"", 4u << 20, error);
    UpdateState next;
    {
        std::lock_guard<std::mutex> l(mu_);
        next = st_;
    }
    next.checking = false;
    next.checked_at = unix_now();
    std::ofstream(root_ + "\\runtime\\config\\update-checked") << next.checked_at << "\n";
    if (!got) {
        next.error = error;
    } else {
        std::string tag = json_string_after(body, "tag_name");
        while (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag.erase(0, 1);
        next.latest = tag;
        next.error.clear();
        // The Windows installer asset: WSM-Setup-<version>.exe.
        next.installer_url.clear(); next.installer_size = 0; next.installer_sha256.clear();
        for (size_t from = 0;;) {
            size_t at = 0;
            const std::string url = json_string_after(body, "browser_download_url", from, &at);
            if (url.empty()) break;
            from = at + 1;
            const std::string name = url.substr(url.find_last_of('/') + 1);
            if (name.rfind("WSM-Setup-", 0) != 0 || name.size() < 5 || name.substr(name.size() - 4) != ".exe") continue;
            if (url.rfind("https://github.com/", 0) != 0) continue;
            next.installer_url = url;
            // Fields of the same asset come before browser_download_url.
            const size_t asset_start = body.rfind("\"url\"", at);
            const size_t size_at = body.rfind("\"size\":", at);
            if (size_at != std::string::npos && (asset_start == std::string::npos || size_at > asset_start))
                next.installer_size = std::strtoull(body.c_str() + size_at + 7, nullptr, 10);
            size_t digest_at = 0;
            const std::string digest = json_string_after(body, "digest", asset_start == std::string::npos ? 0 : asset_start, &digest_at);
            if (digest_at < at && digest.rfind("sha256:", 0) == 0) next.installer_sha256 = digest.substr(7);
            break;
        }
        next.available = !tag.empty() && compare_versions(tag, next.current) > 0 && !next.installer_url.empty();
        if (next.available) next.winget = detect_winget();
    }
    std::lock_guard<std::mutex> l(mu_);
    st_ = next;
}

void Updater::tick(bool runtime_stopped) {
    UpdateState s = state();
    if (s.checking || s.installing) return;
    if (unix_now() - s.checked_at > 24 * 3600) { check_async(); return; }
    if (s.available && s.automatic && runtime_stopped) {
        std::string error;
        install(error);
    }
}

bool Updater::install(std::string& error) {
    // The installer would install WSM on this PC (and outside this folder): a portable copy is
    // updated by replacing its bin, ui and src folders from the new portable package.
    if (wsm::core::portable_mode()) {
        error = "This is a portable WSM. Update it by extracting the new portable package over this folder while WSM is closed.";
        return false;
    }
    UpdateState s = state();
    if (!s.available) { error = "WSM is up to date."; return false; }
    if (s.installing) { error = "The update is already being installed."; return false; }
    { std::lock_guard<std::mutex> l(mu_); st_.installing = true; st_.error.clear(); }
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const fs::path bin = fs::path(exe).parent_path();
    const std::wstring manager = (bin / L"WsmManager.exe").wstring();
    std::wstring cmd;
    if (s.winget) {
        cmd = L"\"" + system_cmd() + L"\" /c winget upgrade --id " + widen(kWingetId) +
              L" -e --silent --accept-package-agreements --accept-source-agreements --disable-interactivity"
              L" --override \"/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /UPGRADE=1\" & start \"\" \"" + manager + L"\"";
    } else {
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        const fs::path dir = fs::path(tmp) / L"WSM-Update";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const fs::path setup = dir / (L"WSM-Setup-" + widen(s.latest) + L".exe");
        std::string dl_error;
        bool ok = https_get(widen(s.installer_url), nullptr, setup.wstring(), 1ull << 31, dl_error);
        if (ok && s.installer_size && fs::file_size(setup, ec) != s.installer_size) { ok = false; dl_error = "The downloaded update is incomplete."; }
        if (ok && !s.installer_sha256.empty()) {
            std::string hex;
            if (!sha256_file(setup, hex) || hex != s.installer_sha256) { ok = false; dl_error = "The downloaded update didn't match its published checksum."; }
        }
        if (!ok) {
            fs::remove(setup, ec);
            std::lock_guard<std::mutex> l(mu_);
            st_.installing = false; st_.error = dl_error; error = dl_error;
            return false;
        }
        const fs::path app = bin.parent_path();
        cmd = L"\"" + system_cmd() + L"\" /c \"\"" + setup.wstring() + L"\" /VERYSILENT /SUPPRESSMSGBOXES /NORESTART /UPGRADE=1 /DIR=\"" +
              app.wstring() + L"\" & start \"\" \"" + manager + L"\"\"";
    }
    if (!launch_detached(cmd)) {
        std::lock_guard<std::mutex> l(mu_);
        st_.installing = false; st_.error = "The update couldn't be started."; error = st_.error;
        return false;
    }
    return true;
}

} // namespace wsm::runtime
