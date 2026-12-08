#pragma once
#include "wsm/paths.hpp"
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

namespace wsm::runtime {
// Restrict a file or directory to the current account, including inherited permissions.
inline bool restrict_to_current_account(const std::filesystem::path& path, bool directory = false) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<unsigned char> bytes(size);
    bool ok = size && GetTokenInformation(token, TokenUser, bytes.data(), size, &size);
    CloseHandle(token);
    if (!ok) return false;
    auto* sid = reinterpret_cast<TOKEN_USER*>(bytes.data())->User.Sid;
    EXPLICIT_ACCESSW entry{};
    entry.grfAccessPermissions = FILE_ALL_ACCESS;
    entry.grfAccessMode = SET_ACCESS;
    entry.grfInheritance = directory ? SUB_CONTAINERS_AND_OBJECTS_INHERIT : NO_INHERITANCE;
    entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    entry.Trustee.TrusteeType = TRUSTEE_IS_USER;
    entry.Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid);
    PACL acl = nullptr;
    if (SetEntriesInAclW(1, &entry, nullptr, &acl) != ERROR_SUCCESS) return false;
    std::wstring name = path.wstring();
    DWORD rc = SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, acl, nullptr);
    LocalFree(acl);
    if (rc != ERROR_SUCCESS) return false;
    PACL actual = nullptr; PSECURITY_DESCRIPTOR descriptor = nullptr;
    rc = GetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                               nullptr, nullptr, &actual, nullptr, &descriptor);
    if (rc != ERROR_SUCCESS) return false;
    ACL_SIZE_INFORMATION info{}; void* item = nullptr;
    SECURITY_DESCRIPTOR_CONTROL control{}; DWORD revision = 0;
    ok = actual && GetSecurityDescriptorControl(descriptor, &control, &revision) &&
         (control & SE_DACL_PROTECTED) && GetAclInformation(actual, &info, sizeof(info), AclSizeInformation) &&
         info.AceCount == 1 && GetAce(actual, 0, &item);
    if (ok) {
        auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(item);
        ok = ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && EqualSid(sid, &ace->SidStart) &&
             (ace->Mask & FILE_ALL_ACCESS) == FILE_ALL_ACCESS;
    }
    LocalFree(descriptor);
    return ok;
}

inline bool same_key_contents(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::ifstream x(a, std::ios::binary), y(b, std::ios::binary);
    if (!x || !y) return false;
    return std::string(std::istreambuf_iterator<char>(x), {}) == std::string(std::istreambuf_iterator<char>(y), {});
}

// Whether `path` has a protected DACL (one that ignores its folder's permissions), as
// restrict_to_current_account() leaves it.
inline bool dacl_protected(const std::filesystem::path& path) {
    PACL dacl = nullptr; PSECURITY_DESCRIPTOR descriptor = nullptr;
    std::wstring name = path.wstring();
    if (GetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                              nullptr, nullptr, &dacl, nullptr, &descriptor) != ERROR_SUCCESS) return false;
    SECURITY_DESCRIPTOR_CONTROL control{}; DWORD revision = 0;
    const bool is = GetSecurityDescriptorControl(descriptor, &control, &revision) && (control & SE_DACL_PROTECTED);
    LocalFree(descriptor);
    return is;
}

// Drops a file's own permissions so it has its folder's again (needs WRITE_DAC: the owner).
inline bool inherit_folder_permissions(const std::filesystem::path& path) {
    ACL empty{};
    if (!InitializeAcl(&empty, sizeof(empty), ACL_REVISION)) return false;
    std::wstring name = path.wstring();
    return SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION | UNPROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, &empty, nullptr) == ERROR_SUCCESS;
}

// FNV-1a of a string as 16 hex digits: stable folder names that reveal nothing.
inline std::string fnv1a_hex(const std::string& text) {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : text) { h ^= c; h *= 1099511628211ull; }
    std::ostringstream id; id << std::hex << std::setw(16) << std::setfill('0') << h;
    return id.str();
}

// The current account's SID as text (S-1-5-21-...), empty if unavailable.
inline std::string current_user_sid() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<unsigned char> bytes(size);
    const bool ok = size && GetTokenInformation(token, TokenUser, bytes.data(), size, &size);
    CloseHandle(token);
    if (!ok) return {};
    LPSTR text = nullptr;
    if (!ConvertSidToStringSidA(reinterpret_cast<TOKEN_USER*>(bytes.data())->User.Sid, &text)) return {};
    std::string sid(text);
    LocalFree(text);
    return sid;
}

// A copy of `key` in `dir`, both readable by this account alone (OpenSSH refuses a key others
// can read). Refreshed when the key changes. Empty when the drive can't enforce that.
inline std::string protected_key_copy(const std::filesystem::path& key, const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec || !restrict_to_current_account(dir, true)) return {};
    const fs::path copy = dir / "id_ed25519";
    if (same_key_contents(key, copy) && restrict_to_current_account(copy)) return copy.string();
    const fs::path temp = dir / ("key-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetCurrentThreadId()) + ".tmp");
    if (!CopyFileW(key.c_str(), temp.c_str(), TRUE)) return {};
    const bool safe = restrict_to_current_account(temp) &&
        MoveFileExW(temp.c_str(), copy.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!safe) { DeleteFileW(temp.c_str()); return {}; }
    return restrict_to_current_account(copy) ? copy.string() : std::string{};
}

// The guest key remains in its install. If that drive cannot enforce ACLs, use a
// protected per-install copy on the Windows profile drive, never one shared by installs.
//
// Portable mode (a `wsm-portable` marker in the root): the folder travels between PCs and
// accounts, and an account's SID differs on every PC, so the key is NOT locked in place (that
// would lock out the next PC). Each account uses its own locked copy inside the folder,
// cache\ssh\<account>\. Only a drive without ACLs (FAT/exFAT) needs the profile copy.
inline std::string ssh_private_key_path_impl(const std::string& root, bool force_profile_copy) {
    namespace fs = std::filesystem;
    const fs::path key = fs::path(root) / "runtime" / "config" / "guest" / "id_ed25519";
    std::error_code ec;
    if (!fs::is_regular_file(key, ec)) return {};
    if (!force_profile_copy && wsm::core::is_portable_root(root)) {
        // A key an installed WSM locked to its account (a folder made portable): give it the
        // folder's permissions, so the next PC's account can read it. Best effort: only the
        // owner may; otherwise `wsm repair-access` replaces the key.
        if (dacl_protected(key)) inherit_folder_permissions(key);
        const auto sid = current_user_sid();
        if (sid.empty()) return {};
        const auto copy = protected_key_copy(key, fs::path(root) / "cache" / "ssh" / fnv1a_hex(sid));
        if (!copy.empty()) return copy;
    } else if (!force_profile_copy && restrict_to_current_account(key)) {
        return key.string();
    }
    char local[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", local, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    // Stable identity, rather than the same filename for unrelated WSM roots.
    return protected_key_copy(key, fs::path(local) / "WSM" / "ssh" / fnv1a_hex(fs::path(root).lexically_normal().string()));
}
inline std::string ssh_private_key_path(const std::string& root) {
    return ssh_private_key_path_impl(root, false);
}
}
