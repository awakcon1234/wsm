#pragma once
// wsm remote: a web server for using the macOS runtime from a browser on another computer
// (full desktop stream with keyboard and mouse, clipboard, files) and for remote AI agents
// (the MCP server over HTTP at /mcp). See docs/REMOTE.md.

#include <windows.h>
#include <bcrypt.h>

#include <filesystem>
#include <fstream>
#include <string>

namespace wsm::remote {

constexpr int kDefaultPort = 17430;  // 17421 is wsmd, 17422 its Windows-drives share

// Serves until stopped (POST /api/shutdown from this PC, or Ctrl+C). argv as given to wsm.exe.
int run(int argc, char** argv);

// Files under <root>\runtime\config shared with wsmd, which starts and stops the server.
inline std::string token_path(const std::string& wsm_root) { return wsm_root + "\\runtime\\config\\remote-token"; }
inline std::string state_path(const std::string& wsm_root) { return wsm_root + "\\runtime\\config\\remote-state.json"; }
inline std::string autostart_path(const std::string& wsm_root) { return wsm_root + "\\runtime\\config\\remote-autostart"; }

// 192 random bits as 48 hex digits.
inline std::string new_token() {
    unsigned char b[24] = {};
    BCryptGenRandom(nullptr, b, sizeof(b), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    static const char* hex = "0123456789abcdef";
    std::string t;
    for (unsigned char c : b) { t += hex[c >> 4]; t += hex[c & 15]; }
    return t;
}

inline bool save_token(const std::string& wsm_root, const std::string& token) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(token_path(wsm_root)).parent_path(), ec);
    std::ofstream f(token_path(wsm_root), std::ios::binary | std::ios::trunc);
    f << token << "\n";
    return static_cast<bool>(f);
}

// The token, created (random) on first use.
inline std::string load_or_create_token(const std::string& wsm_root) {
    std::string t;
    {
        std::ifstream f(token_path(wsm_root), std::ios::binary);
        std::getline(f, t);
    }
    while (!t.empty() && (t.back() == '\r' || t.back() == '\n' || t.back() == ' ')) t.pop_back();
    if (t.size() >= 16) return t;
    t = new_token();
    save_token(wsm_root, t);
    return t;
}

} // namespace wsm::remote
