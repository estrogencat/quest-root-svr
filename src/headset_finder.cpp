#include "headset_finder.h"

#include "util.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <tlhelp32.h>

#include <map>
#include <set>
#include <vector>

static std::set<DWORD> StreamerPids() {
    std::set<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;
    PROCESSENTRY32W pe{sizeof pe};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (_wcsicmp(pe.szExeFile, L"VirtualDesktop.Streamer.exe") == 0) pids.insert(pe.th32ProcessID);
    }
    CloseHandle(snap);
    return pids;
}

static bool IsLanAddress(DWORD addr_net) {
    unsigned char a = addr_net & 0xff, b = (addr_net >> 8) & 0xff;
    return a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) ||
           (a == 100 && b >= 64 && b <= 127);  // tailscale and other cgnat-style setups
}

std::string FindHeadsetIpFromVirtualDesktop() {
    std::set<DWORD> pids = StreamerPids();
    if (pids.empty()) return {};

    ULONG size = 0;
    GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
    std::vector<char> buf;
    DWORD res = ERROR_INSUFFICIENT_BUFFER;
    for (int tries = 0; tries < 3 && res == ERROR_INSUFFICIENT_BUFFER; tries++) {
        size += 1024;  // table can grow between calls
        buf.resize(size);
        res = GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
    }
    if (res != NO_ERROR) return {};

    // most-used remote address wins, in case there's more than one
    std::map<DWORD, int> counts;
    auto table = reinterpret_cast<MIB_TCPTABLE_OWNER_PID*>(buf.data());
    for (DWORD i = 0; i < table->dwNumEntries; i++) {
        const auto& row = table->table[i];
        if (row.dwState != MIB_TCP_STATE_ESTAB || !pids.count(row.dwOwningPid)) continue;
        if (!IsLanAddress(row.dwRemoteAddr)) continue;
        counts[row.dwRemoteAddr]++;
    }
    if (counts.empty()) return {};

    DWORD best = 0;
    int best_n = 0;
    for (auto& [addr, n] : counts) {
        if (n > best_n) best = addr, best_n = n;
    }
    char text[INET_ADDRSTRLEN] = {};
    in_addr ia{};
    ia.S_un.S_addr = best;
    inet_ntop(AF_INET, &ia, text, sizeof text);
    return text;
}
