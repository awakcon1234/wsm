#pragma once
// Counts SSH connections into the runtime that WSM did not open itself: `wsm shell`/`wsm exec`,
// plain ssh/scp, an editor's remote-SSH session. wsmd treats them as activity, so the runtime is
// not paused (vCPUs stopped) under a build that runs with no app window open.
//
// A connection is a host TCP connection to 127.0.0.1:<ssh_port> (QEMU's forward). Ones owned by
// wsmd's own ssh.exe children (window tracking, installs, setup) are excluded by walking each
// owner's parent chain.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <tlhelp32.h>

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace wsm::runtime {

// True when `pid` is `ancestor` or descends from it within a few generations. `parents` maps a
// process to its parent. Bounded, because Windows reuses process IDs and a stale parent ID can
// form a cycle.
inline bool process_descends_from(uint32_t pid, uint32_t ancestor,
                                  const std::unordered_map<uint32_t, uint32_t>& parents) {
    for (int depth = 0; depth < 8 && pid != 0; ++depth) {
        if (pid == ancestor) return true;
        auto it = parents.find(pid);
        if (it == parents.end() || it->second == pid) return false;
        pid = it->second;
    }
    return false;
}

inline size_t count_external_owners(const std::vector<uint32_t>& owners, uint32_t self,
                                    const std::unordered_map<uint32_t, uint32_t>& parents) {
    size_t n = 0;
    for (auto pid : owners) if (!process_descends_from(pid, self, parents)) ++n;
    return n;
}

inline std::unordered_map<uint32_t, uint32_t> process_parents() {
    std::unordered_map<uint32_t, uint32_t> parents;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return parents;
    PROCESSENTRY32W e{}; e.dwSize = sizeof(e);
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e))
        parents[e.th32ProcessID] = e.th32ParentProcessID;
    CloseHandle(snap);
    return parents;
}

// Owner PIDs of established client connections to 127.0.0.1:<port>.
inline std::vector<uint32_t> loopback_client_owners(int port) {
    std::vector<uint32_t> owners;
    ULONG size = 0;
    if (GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0) != ERROR_INSUFFICIENT_BUFFER)
        return owners;
    std::vector<unsigned char> buf(size + 4096);
    size = static_cast<ULONG>(buf.size());
    if (GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0) != NO_ERROR)
        return owners;
    const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
    const DWORD loopback = htonl(INADDR_LOOPBACK);
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& row = table->table[i];
        if (row.dwState != MIB_TCP_STATE_ESTAB) continue;
        if (row.dwRemoteAddr != loopback) continue;
        if (ntohs(static_cast<u_short>(row.dwRemotePort)) != port) continue;
        owners.push_back(row.dwOwningPid);
    }
    return owners;
}

inline size_t count_user_ssh_sessions(int ssh_port) {
    const auto owners = loopback_client_owners(ssh_port);
    if (owners.empty()) return 0;
    return count_external_owners(owners, GetCurrentProcessId(), process_parents());
}

} // namespace wsm::runtime
