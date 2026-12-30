/**
 * PORTS.CPP  –  REMOTE PORT INSPECTION ENGINE
 *
 * Sender-side client + Receiver-side server.
 *
 * Receiver port collection:
 *   Linux   : /proc/net/tcp, tcp6, udp, udp6  +  /proc/PID/cmdline
 *   macOS   : popen("lsof -nP -iTCP -iUDP -sTCP:LISTEN")
 *   Windows : GetExtendedTcpTable / GetExtendedUdpTable  (iphlpapi)
 *
 * All collected entries are serialised as PortEntry wire structs and
 * streamed back to the sender after a PortResponse header.
 */

#include "ports.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <ctype.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <processthreadsapi.h>
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "ws2_32.lib")
#else
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#endif

#ifdef __APPLE__
#include <sys/proc_info.h>
#include <libproc.h>
#include <sys/sysctl.h>
#endif

/* ─── C++ includes (file is compiled as C++) ─────────────────── */
#include <string>
#include <vector>
#include <sstream>
#include <iomanip>
#include <fstream>
#include <algorithm>
#include <map>
#include <unordered_map>
#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <memory>
#include <system_error>

/* ─── Global debug flag ──────────────────────────────────────── */
static bool g_debug = false;
#define DEBUG_PRINT(fmt, ...)                                    \
    do                                                           \
    {                                                            \
        if (g_debug)                                             \
            fprintf(stderr, "[DEBUG] " fmt "\n", ##__VA_ARGS__); \
    } while (0)

/* ─── I/O helpers ─────────────────────────────────────────────── */
static int send_all(int sock, const void *buf, size_t size)
{
    const char *p = (const char *)buf;
    size_t sent = 0;
    while (sent < size)
    {
        int n;
#ifdef _WIN32
        n = send(sock, p + sent, (int)(size - sent), 0);
#else
        n = (int)send(sock, p + sent, size - sent, 0);
#endif
        if (n <= 0)
        {
            if (n < 0)
            {
#ifdef _WIN32
                if (WSAGetLastError() == WSAEINTR)
                    continue;
#else
                if (errno == EINTR)
                    continue;
#endif
            }
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static int recv_all(int sock, void *buf, size_t size)
{
    char *p = (char *)buf;
    size_t got = 0;
    while (got < size)
    {
        int n;
#ifdef _WIN32
        n = recv(sock, p + got, (int)(size - got), 0);
#else
        n = (int)recv(sock, p + got, size - got, 0);
#endif
        if (n <= 0)
        {
            if (n < 0)
            {
#ifdef _WIN32
                if (WSAGetLastError() == WSAEINTR)
                    continue;
#else
                if (errno == EINTR)
                    continue;
#endif
            }
            return -1;
        }
        got += (size_t)n;
    }
    return 0;
}

/* Receiver-side service I/O: non-blocking sockets, stop polling and an
 * absolute 30 s deadline for each complete read/write operation. */

#ifdef _WIN32
#define PORTS_FD_SET(s, set) FD_SET((SOCKET)(s), (set))
#else
#define PORTS_FD_SET(s, set) FD_SET((s), (set))
#endif

static int ports_wait(int sock, int for_write, ports_stop_fn stop,
                      std::chrono::steady_clock::time_point deadline)
{
    for (;;)
    {
        fd_set fds;
        struct timeval tv;
        int r;
        const auto now = std::chrono::steady_clock::now();
        if ((stop && stop()) || now >= deadline)
            return -1;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - now).count();
        FD_ZERO(&fds);
#ifndef _WIN32
        if (sock >= FD_SETSIZE)
            return -1;
#endif
        PORTS_FD_SET(sock, &fds);
        tv.tv_sec = remaining >= 1000 ? 1 : 0;
        tv.tv_usec = remaining >= 1000 ? 0 : (remaining % 1000) * 1000;
#ifdef _WIN32
        r = select(0, for_write ? nullptr : &fds,
                   for_write ? &fds : nullptr, nullptr, &tv);
#else
        r = select(sock + 1, for_write ? nullptr : &fds,
                   for_write ? &fds : nullptr, nullptr, &tv);
#endif
        if (r > 0)
            return 0;
        if (r < 0)
        {
#ifdef _WIN32
            if (WSAGetLastError() == WSAEINTR)
                continue;
#else
            if (errno == EINTR)
                continue;
#endif
            return -1;
        }
    }
}

/* Accepted sockets are non-blocking: select-for-write only promises some
 * space, so a blocking send() could still outlive the stop flag. */
static void ports_set_nonblocking(int sock)
{
#ifdef _WIN32
    u_long one = 1;
    ioctlsocket((SOCKET)sock, FIONBIO, &one);
#else
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags >= 0)
        fcntl(sock, F_SETFL, flags | O_NONBLOCK);
#endif
}

static int recv_all_stop(int sock, void *buf, size_t size, ports_stop_fn stop,
                         std::chrono::milliseconds timeout =
                             std::chrono::milliseconds(30000))
{
    char *p = (char *)buf;
    size_t got = 0;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (got < size)
    {
        int n;
        if (std::chrono::steady_clock::now() >= deadline ||
            ports_wait(sock, 0, stop, deadline) < 0)
            return -1;
#ifdef _WIN32
        n = recv(sock, p + got, (int)(size - got), 0);
#else
        n = (int)recv(sock, p + got, size - got, 0);
#endif
        if (n <= 0)
        {
#ifdef _WIN32
            if (n < 0 && (WSAGetLastError() == WSAEINTR ||
                          WSAGetLastError() == WSAEWOULDBLOCK))
                continue;
#else
            if (n < 0 && (errno == EINTR || errno == EAGAIN ||
                          errno == EWOULDBLOCK))
                continue;
#endif
            return -1;
        }
        got += (size_t)n;
    }
    return 0;
}

static int send_all_stop(int sock, const void *buf, size_t size, ports_stop_fn stop)
{
    const char *p = (const char *)buf;
    size_t sent = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (sent < size)
    {
        int n;
        if (std::chrono::steady_clock::now() >= deadline ||
            ports_wait(sock, 1, stop, deadline) < 0)
            return -1;
#ifdef _WIN32
        n = send(sock, p + sent, (int)(size - sent), 0);
#else
        n = (int)send(sock, p + sent, size - sent, 0);
#endif
        if (n <= 0)
        {
#ifdef _WIN32
            if (n < 0 && (WSAGetLastError() == WSAEINTR ||
                          WSAGetLastError() == WSAEWOULDBLOCK))
                continue;
#else
            if (n < 0 && (errno == EINTR || errno == EAGAIN ||
                          errno == EWOULDBLOCK))
                continue;
#endif
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

#ifdef _WIN32
/* ─── Windows socket initialization ──────────────────────────── */
static bool ensure_winsock(int *error_out = nullptr)
{
    WSADATA wsaData;
    const int rc = WSAStartup(MAKEWORD(2, 2), &wsaData);
    if (rc != 0)
    {
        if (error_out)
            *error_out = rc;
        fprintf(stderr, "[PORTS] WSAStartup failed: %d\n", rc);
        return false;
    }
    return true;
}
#endif

/* ════════════════════════════════════════════════════════════════
 * PLATFORM: COLLECT PORT ENTRIES
 * ════════════════════════════════════════════════════════════════ */

#ifdef _WIN32
/* ── Windows ───────────────────────────────────────────────────── */

static std::string win_process_name(DWORD pid)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return "?";
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    std::string name = "?";

    if (Process32FirstW(snap, &pe))
    {
        do
        {
            if (pe.th32ProcessID == pid)
            {
                const int bytes = WideCharToMultiByte(CP_UTF8, 0, pe.szExeFile, -1,
                                                       nullptr, 0, nullptr, nullptr);
                if (bytes > 1) {
                    std::string utf8((size_t)bytes, '\0');
                    const int written = WideCharToMultiByte(
                        CP_UTF8, 0, pe.szExeFile, -1, utf8.data(), bytes,
                        nullptr, nullptr);
                    if (written == bytes) {
                        utf8.resize((size_t)bytes - 1);
                        name = utf8;
                    }
                }
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);

    // Extract just the filename without path
    size_t pos = name.find_last_of("\\/");
    if (pos != std::string::npos)
    {
        name = name.substr(pos + 1);
    }
    return name;
}

static uint8_t win_tcp_state(DWORD s)
{
    switch (s)
    {
    case MIB_TCP_STATE_CLOSED:
        return PSTATE_CLOSE;
    case MIB_TCP_STATE_LISTEN:
        return PSTATE_LISTEN;
    case MIB_TCP_STATE_SYN_SENT:
        return PSTATE_SYN_SENT;
    case MIB_TCP_STATE_SYN_RCVD:
        return PSTATE_SYN_RECV;
    case MIB_TCP_STATE_ESTAB:
        return PSTATE_ESTABLISHED;
    case MIB_TCP_STATE_FIN_WAIT1:
        return PSTATE_FIN_WAIT1;
    case MIB_TCP_STATE_FIN_WAIT2:
        return PSTATE_FIN_WAIT2;
    case MIB_TCP_STATE_CLOSE_WAIT:
        return PSTATE_CLOSE_WAIT;
    case MIB_TCP_STATE_CLOSING:
        return PSTATE_CLOSING;
    case MIB_TCP_STATE_LAST_ACK:
        return PSTATE_LAST_ACK;
    case MIB_TCP_STATE_TIME_WAIT:
        return PSTATE_TIME_WAIT;
    default:
        return PSTATE_UNKNOWN;
    }
}

static std::vector<PortEntry> collect_ports_windows(uint8_t proto_filter)
{
    std::vector<PortEntry> out;
    DEBUG_PRINT("Collecting ports on Windows, filter=%d", proto_filter);

    /* ── TCP IPv4 ── */
    if (proto_filter == 0 || proto_filter == 2)
    {
        ULONG sz = 0;
        DWORD result;

        // First call to get size
        result = GetExtendedTcpTable(nullptr, &sz, FALSE, AF_INET,
                                     TCP_TABLE_OWNER_PID_ALL, 0);
        if (result == ERROR_INSUFFICIENT_BUFFER && sz > 0)
        {
            std::vector<BYTE> buf(sz);
            result = GetExtendedTcpTable(buf.data(), &sz, FALSE, AF_INET,
                                         TCP_TABLE_OWNER_PID_ALL, 0);
            if (result == NO_ERROR)
            {
                auto *tbl = (MIB_TCPTABLE_OWNER_PID *)buf.data();
                DEBUG_PRINT("Found %d TCP IPv4 entries", tbl->dwNumEntries);

                for (DWORD i = 0; i < tbl->dwNumEntries; i++)
                {
                    auto &row = tbl->table[i];
                    PortEntry e = {};
                    e.proto = 0;
                    e.ip_ver = 4;
                    e.state = win_tcp_state(row.dwState);
                    e.local_port = ntohs((uint16_t)row.dwLocalPort);
                    e.remote_port = ntohs((uint16_t)row.dwRemotePort);

                    // Convert IP addresses (already in network byte order)
                    memcpy(e.local_ip, &row.dwLocalAddr, 4);
                    memcpy(e.remote_ip, &row.dwRemoteAddr, 4);

                    e.pid = row.dwOwningPid;
                    auto name = win_process_name(row.dwOwningPid);
                    strncpy(e.process, name.c_str(), sizeof(e.process) - 1);
                    e.process[sizeof(e.process) - 1] = '\0';

                    out.push_back(e);
                }
            }
        }

        /* TCP IPv6 */
        sz = 0;
        result = GetExtendedTcpTable(nullptr, &sz, FALSE, AF_INET6,
                                     TCP_TABLE_OWNER_PID_ALL, 0);
        if (result == ERROR_INSUFFICIENT_BUFFER && sz > 0)
        {
            std::vector<BYTE> buf(sz);
            result = GetExtendedTcpTable(buf.data(), &sz, FALSE, AF_INET6,
                                         TCP_TABLE_OWNER_PID_ALL, 0);
            if (result == NO_ERROR)
            {
                auto *tbl = (MIB_TCP6TABLE_OWNER_PID *)buf.data();
                DEBUG_PRINT("Found %d TCP IPv6 entries", tbl->dwNumEntries);

                for (DWORD i = 0; i < tbl->dwNumEntries; i++)
                {
                    auto &row = tbl->table[i];
                    PortEntry e = {};
                    e.proto = 0;
                    e.ip_ver = 6;
                    e.state = win_tcp_state(row.dwState);
                    e.local_port = ntohs((uint16_t)row.dwLocalPort);
                    e.remote_port = ntohs((uint16_t)row.dwRemotePort);

                    // Copy IPv6 addresses (16 bytes each)
                    memcpy(e.local_ip, row.ucLocalAddr, 16);
                    memcpy(e.remote_ip, row.ucRemoteAddr, 16);

                    e.pid = row.dwOwningPid;
                    auto name = win_process_name(row.dwOwningPid);
                    strncpy(e.process, name.c_str(), sizeof(e.process) - 1);
                    e.process[sizeof(e.process) - 1] = '\0';

                    out.push_back(e);
                }
            }
        }
    }

    /* ── UDP ── */
    if (proto_filter == 1 || proto_filter == 2)
    {
        ULONG sz = 0;
        DWORD result;

        // UDP IPv4
        result = GetExtendedUdpTable(nullptr, &sz, FALSE, AF_INET,
                                     UDP_TABLE_OWNER_PID, 0);
        if (result == ERROR_INSUFFICIENT_BUFFER && sz > 0)
        {
            std::vector<BYTE> buf(sz);
            result = GetExtendedUdpTable(buf.data(), &sz, FALSE, AF_INET,
                                         UDP_TABLE_OWNER_PID, 0);
            if (result == NO_ERROR)
            {
                auto *tbl = (MIB_UDPTABLE_OWNER_PID *)buf.data();
                DEBUG_PRINT("Found %d UDP IPv4 entries", tbl->dwNumEntries);

                for (DWORD i = 0; i < tbl->dwNumEntries; i++)
                {
                    auto &row = tbl->table[i];
                    PortEntry e = {};
                    e.proto = 1;
                    e.ip_ver = 4;
                    e.state = PSTATE_UNKNOWN;
                    e.local_port = ntohs((uint16_t)row.dwLocalPort);

                    memcpy(e.local_ip, &row.dwLocalAddr, 4);

                    e.pid = row.dwOwningPid;
                    auto name = win_process_name(row.dwOwningPid);
                    strncpy(e.process, name.c_str(), sizeof(e.process) - 1);
                    e.process[sizeof(e.process) - 1] = '\0';

                    out.push_back(e);
                }
            }
        }

        // UDP IPv6 (if supported)
        sz = 0;
        result = GetExtendedUdpTable(nullptr, &sz, FALSE, AF_INET6,
                                     UDP_TABLE_OWNER_PID, 0);
        if (result == ERROR_INSUFFICIENT_BUFFER && sz > 0)
        {
            std::vector<BYTE> buf(sz);
            result = GetExtendedUdpTable(buf.data(), &sz, FALSE, AF_INET6,
                                         UDP_TABLE_OWNER_PID, 0);
            if (result == NO_ERROR)
            {
                auto *tbl = (MIB_UDP6TABLE_OWNER_PID *)buf.data();
                DEBUG_PRINT("Found %d UDP IPv6 entries", tbl->dwNumEntries);

                for (DWORD i = 0; i < tbl->dwNumEntries; i++)
                {
                    auto &row = tbl->table[i];
                    PortEntry e = {};
                    e.proto = 1;
                    e.ip_ver = 6;
                    e.state = PSTATE_UNKNOWN;
                    e.local_port = ntohs((uint16_t)row.dwLocalPort);

                    memcpy(e.local_ip, row.ucLocalAddr, 16);

                    e.pid = row.dwOwningPid;
                    auto name = win_process_name(row.dwOwningPid);
                    strncpy(e.process, name.c_str(), sizeof(e.process) - 1);
                    e.process[sizeof(e.process) - 1] = '\0';

                    out.push_back(e);
                }
            }
        }
    }

    DEBUG_PRINT("Total collected entries: %zu", out.size());
    return out;
}

#elif defined(__linux__)
/* ── Linux  (/proc/net) ────────────────────────────────────────── */

#include <dirent.h>
#include <sys/types.h>
#include <unistd.h>

static std::string linux_cmdline(uint32_t pid, bool full_path = false)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%u/cmdline", pid);
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open())
        return "?";

    std::string cmd;
    std::getline(f, cmd, '\0');

    if (!full_path)
    {
        // Extract just the basename
        auto pos = cmd.rfind('/');
        if (pos != std::string::npos)
            cmd = cmd.substr(pos + 1);
    }

    if (cmd.empty())
        return "?";
    if (cmd.size() > 62)
        cmd.resize(62);
    return cmd;
}

/* Convert 8-hex-char little-endian IPv4 to bytes */
static void parse_hex_ipv4(const std::string &s, uint8_t out[16])
{
    uint32_t n = (uint32_t)strtoul(s.c_str(), nullptr, 16);
    // /proc/net stores in host byte order on LE machines
    out[0] = (uint8_t)(n & 0xFF);
    out[1] = (uint8_t)((n >> 8) & 0xFF);
    out[2] = (uint8_t)((n >> 16) & 0xFF);
    out[3] = (uint8_t)((n >> 24) & 0xFF);
}

static void parse_hex_ipv6(const std::string &s, uint8_t out[16])
{
    /* /proc/net/tcp6 prints four host-order 32-bit words as 8 hex digits
     * each (%08X%08X%08X%08X).  On little-endian hosts one word's bytes in
     * the printed number are reversed relative to its in-memory order, so
     * reverse each 4-byte group to recover the network-order bytes. */
    for (int word = 0; word < 4; word++)
    {
        uint32_t n = (uint32_t)strtoul(s.substr((size_t)word * 8, 8).c_str(),
                                       nullptr, 16);
#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && \
    __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        out[word * 4 + 0] = (uint8_t)((n >> 24) & 0xFF);
        out[word * 4 + 1] = (uint8_t)((n >> 16) & 0xFF);
        out[word * 4 + 2] = (uint8_t)((n >> 8) & 0xFF);
        out[word * 4 + 3] = (uint8_t)(n & 0xFF);
#else
        out[word * 4 + 0] = (uint8_t)(n & 0xFF);
        out[word * 4 + 1] = (uint8_t)((n >> 8) & 0xFF);
        out[word * 4 + 2] = (uint8_t)((n >> 16) & 0xFF);
        out[word * 4 + 3] = (uint8_t)((n >> 24) & 0xFF);
#endif
    }
}

using InodePidMap = std::unordered_map<uint64_t, uint32_t>;

/* Build a map inode-to-pid by scanning proc-pid-fd - OPTIMIZED VERSION */
static InodePidMap build_inode_map()
{
    InodePidMap map;
    DIR *proc = opendir("/proc");
    if (!proc)
    {
        DEBUG_PRINT("Cannot open /proc");
        return map;
    }

    struct dirent *entry;
    while ((entry = readdir(proc)) != NULL)
    {
        if (entry->d_type != DT_DIR)
            continue;

        // Check if directory name is a number (PID)
        char *endptr;
        long pid = strtol(entry->d_name, &endptr, 10);
        if (*endptr != '\0')
            continue; // Not a PID

        // Build path to fd directory
        char fd_path[256];
        snprintf(fd_path, sizeof(fd_path), "/proc/%ld/fd", pid);

        DIR *fd_dir = opendir(fd_path);
        if (!fd_dir)
            continue;

        struct dirent *fd_entry;
        while ((fd_entry = readdir(fd_dir)) != NULL)
        {
            if (fd_entry->d_type != DT_LNK)
                continue;

            char link_path[256];
            snprintf(link_path, sizeof(link_path), "/proc/%ld/fd/%s", pid, fd_entry->d_name);

            char link_target[256];
            ssize_t len = readlink(link_path, link_target, sizeof(link_target) - 1);
            if (len < 0)
                continue;
            link_target[len] = '\0';

            // Check for socket inode pattern: socket:[12345].  A process can
            // own several sockets; keep every inode (emplace deduplicates
            // the same fd/socket seen more than once).
            if (strncmp(link_target, "socket:[", 8) == 0)
            {
                char *inode_end = NULL;
                uint64_t inode = (uint64_t)strtoull(link_target + 8, &inode_end, 10);
                if (inode > 0 && inode_end && *inode_end == ']')
                    map.emplace(inode, (uint32_t)pid);
            }
        }
        closedir(fd_dir);
    }
    closedir(proc);

    DEBUG_PRINT("Built inode map with %zu entries", map.size());
    return map;
}

static uint32_t inode_to_pid(const InodePidMap &map, uint64_t inode)
{
    auto it = map.find(inode);
    return (it == map.end()) ? 0 : it->second;
}

static std::vector<PortEntry> parse_proc_net(const char *path,
                                             uint8_t proto,
                                             bool is_v6,
                                             const InodePidMap &imap)
{
    std::vector<PortEntry> out;
    std::ifstream f(path);
    if (!f.is_open())
    {
        DEBUG_PRINT("Cannot open %s", path);
        return out;
    }

    std::string line;
    std::getline(f, line); // Skip header

    while (std::getline(f, line))
    {
        if (line.empty())
            continue;

        std::istringstream ss(line);
        std::string sl, local, remote, state_hex;
        ss >> sl >> local >> remote >> state_hex;

        // Validate required fields
        if (local.empty() || remote.empty() || state_hex.empty())
        {
            DEBUG_PRINT("Skipping malformed line: %s", line.c_str());
            continue;
        }

        /* Fields after the state column:
         *   tx_queue:rx_queue  tr:tm->when  retrnsmt  uid  timeout  inode  refcount
         * Skip the first five tokens, then read the inode. */
        std::string drop;
        for (int i = 0; i < 5; i++)
            ss >> drop;

        std::string inode_str;
        ss >> inode_str; // inode (refcount follows)

        // Parse local address and port
        auto colon = local.find(':');
        if (colon == std::string::npos)
            continue;
        std::string ip_s = local.substr(0, colon);
        std::string port_s = local.substr(colon + 1);

        // Parse remote address and port
        auto rcolon = remote.find(':');
        if (rcolon == std::string::npos)
            continue;
        std::string rip_s = remote.substr(0, rcolon);
        std::string rport_s = remote.substr(rcolon + 1);

        PortEntry e = {};
        e.proto = proto;
        e.ip_ver = is_v6 ? 6 : 4;

        // Parse state (Linux states match our PSTATE_* values)
        e.state = (uint8_t)strtoul(state_hex.c_str(), nullptr, 16);

        // Parse ports (hex format in /proc/net)
        e.local_port = (uint16_t)strtoul(port_s.c_str(), nullptr, 16);
        e.remote_port = (uint16_t)strtoul(rport_s.c_str(), nullptr, 16);

        // Parse IP addresses
        if (is_v6)
        {
            if (ip_s.length() >= 32)
                parse_hex_ipv6(ip_s, e.local_ip);
            if (rip_s.length() >= 32)
                parse_hex_ipv6(rip_s, e.remote_ip);
        }
        else
        {
            if (ip_s.length() >= 8)
                parse_hex_ipv4(ip_s, e.local_ip);
            if (rip_s.length() >= 8)
                parse_hex_ipv4(rip_s, e.remote_ip);
        }

        // Get PID from inode
        if (!inode_str.empty())
        {
            uint64_t inode = (uint64_t)strtoull(inode_str.c_str(), nullptr, 10);
            e.pid = inode_to_pid(imap, inode);

            if (e.pid > 0)
            {
                auto name = linux_cmdline(e.pid, false);
                strncpy(e.process, name.c_str(), sizeof(e.process) - 1);
                e.process[sizeof(e.process) - 1] = '\0';

                // Get full cmdline
                auto full = linux_cmdline(e.pid, true);
                strncpy(e.cmdline, full.c_str(), sizeof(e.cmdline) - 1);
                e.cmdline[sizeof(e.cmdline) - 1] = '\0';
            }
        }

        out.push_back(e);
    }

    DEBUG_PRINT("Parsed %zu entries from %s", out.size(), path);
    return out;
}

static std::vector<PortEntry> collect_ports_linux(uint8_t proto_filter)
{
    std::vector<PortEntry> out;
    DEBUG_PRINT("Collecting ports on Linux, filter=%d", proto_filter);

    auto imap = build_inode_map();

    if (proto_filter == 0 || proto_filter == 2)
    {
        auto t4 = parse_proc_net("/proc/net/tcp", 0, false, imap);
        auto t6 = parse_proc_net("/proc/net/tcp6", 0, true, imap);
        out.insert(out.end(), t4.begin(), t4.end());
        out.insert(out.end(), t6.begin(), t6.end());
    }
    if (proto_filter == 1 || proto_filter == 2)
    {
        auto u4 = parse_proc_net("/proc/net/udp", 1, false, imap);
        auto u6 = parse_proc_net("/proc/net/udp6", 1, true, imap);
        out.insert(out.end(), u4.begin(), u4.end());
        out.insert(out.end(), u6.begin(), u6.end());
    }

    DEBUG_PRINT("Total collected entries: %zu", out.size());
    return out;
}

#elif defined(__APPLE__)
/* ── macOS (lsof parse with improved parsing) ──────────────────── */

static std::string macos_process_name(pid_t pid)
{
    char path[PROC_PIDPATHINFO_MAXSIZE];
    int ret = proc_pidpath(pid, path, sizeof(path));
    if (ret <= 0)
        return "?";

    // Extract basename
    char *last_slash = strrchr(path, '/');
    if (last_slash)
    {
        return std::string(last_slash + 1);
    }
    return std::string(path);
}

static uint8_t macos_tcp_state_from_name(const std::string &raw)
{
    std::string st;
    for (char c : raw)
    {
        if (c == '_')
            continue;
        st.push_back((char)toupper((unsigned char)c));
    }
    if (st == "LISTEN" || st == "LISTENING")
        return PSTATE_LISTEN;
    if (st == "ESTABLISHED")
        return PSTATE_ESTABLISHED;
    if (st == "SYNSENT")
        return PSTATE_SYN_SENT;
    /* lsof reports SYN_RECV on some dialects (the man page names SYN_RCDV);
     * underscores are stripped above, and lsof's own state-string table uses
     * SYN_RECV. Accept the observed and documented spellings. */
    if (st == "SYNRECV" || st == "SYNRCVD" || st == "SYNRECEIVED" ||
        st == "SYNRCDV" || st == "SYNRCD")
        return PSTATE_SYN_RECV;
    if (st == "FINWAIT1")
        return PSTATE_FIN_WAIT1;
    if (st == "FINWAIT2")
        return PSTATE_FIN_WAIT2;
    if (st == "TIMEWAIT")
        return PSTATE_TIME_WAIT;
    if (st == "CLOSEWAIT")
        return PSTATE_CLOSE_WAIT;
    if (st == "LASTACK")
        return PSTATE_LAST_ACK;
    if (st == "CLOSING")
        return PSTATE_CLOSING;
    if (st == "CLOSED" || st == "CLOSE")
        return PSTATE_CLOSE;
    return PSTATE_UNKNOWN;
}

/* Parse a lsof T field line (leading 'T' already removed).  lsof emits
 * tokens such as "ST=LISTEN" (or "TST=LISTEN"); later T fields may carry
 * queue counters we do not need. */
static bool macos_parse_tcp_state_line(const char *content, uint8_t *out)
{
    std::string s(content ? content : "");
    size_t pos = 0;
    while (pos < s.size())
    {
        size_t end = s.find_first_of(" \t\r\n", pos);
        if (end == std::string::npos)
            end = s.size();
        std::string tok = s.substr(pos, end - pos);
        if (tok.compare(0, 3, "ST=") == 0)
        {
            if (out)
                *out = macos_tcp_state_from_name(tok.substr(3));
            return true;
        }
        if (tok.compare(0, 4, "TST=") == 0)
        {
            if (out)
                *out = macos_tcp_state_from_name(tok.substr(4));
            return true;
        }
        pos = end;
        while (pos < s.size() && isspace((unsigned char)s[pos]))
            pos++;
    }
    return false;
}

/* Parse a single lsof endpoint ("host:port", IPv6 as "[addr]:port") into
 * bytes and port.  Wildcard hosts ("*" or empty) map to an all-zero IP.
 * `type_ver` is the address family from lsof's TYPE field (4 or 6, 0 when
 * unknown): lsof prints both IPv4 INADDR_ANY and IPv6 IN6_IS_ADDR_UNSPECIFIED
 * as "*", so only TYPE distinguishes an IPv6 wildcard from an IPv4 one. */
static bool macos_parse_endpoint(const std::string &ep, uint8_t *ip,
                                 uint8_t *ip_ver, uint16_t *port,
                                 uint8_t type_ver)
{
    auto colon = ep.rfind(':');
    if (colon == std::string::npos)
        return false;

    std::string host = ep.substr(0, colon);
    std::string port_str = ep.substr(colon + 1);
    char *endptr = nullptr;
    long parsed_port = strtol(port_str.c_str(), &endptr, 10);
    if (parsed_port < 0 || parsed_port > 65535 || !endptr || *endptr != '\0')
        return false;

    bool has_brackets = host.size() >= 2 && host.front() == '[' && host.back() == ']';
    if (has_brackets)
        host = host.substr(1, host.size() - 2);

    const bool wildcard = (host == "*" || host.empty());
    const bool colon_host = (host.find(':') != std::string::npos);
    if (has_brackets || colon_host || type_ver == 6)
    {
        *ip_ver = 6;
        if (wildcard)
        {
            memset(ip, 0, 16);
        }
        else if (has_brackets || colon_host)
        {
            auto pct = host.find('%'); // strip scope id (fe80::1%lo0)
            if (pct != std::string::npos)
                host = host.substr(0, pct);
            if (inet_pton(AF_INET6, host.c_str(), ip) != 1)
                memset(ip, 0, 16);
        }
        else
        {
            /* lsof labels an AF_INET6 socket carrying a v4-mapped address
             * (e.g. a dual-stack listener) tIPv6 but prints the dotted IPv4
             * form; encode it as ::ffff:a.b.c.d like Windows/Linux tables. */
            uint8_t v4[4] = {};
            memset(ip, 0, 16);
            if (inet_pton(AF_INET, host.c_str(), v4) == 1)
            {
                ip[10] = 0xff;
                ip[11] = 0xff;
                memcpy(ip + 12, v4, 4);
            }
        }
    }
    else
    {
        *ip_ver = 4;
        if (wildcard || inet_pton(AF_INET, host.c_str(), ip) != 1)
            memset(ip, 0, 4);
    }
    *port = (uint16_t)parsed_port;
    return true;
}

/* Parse an lsof n field: "local" for listeners/UDP, "local->remote" for
 * connected sockets.  A missing remote end stays empty. */
static bool macos_parse_address(const std::string &raw, uint8_t type_ver,
                                PortEntry &e)
{
    std::string addr = raw;
    while (!addr.empty() &&
           (addr.back() == '\n' || addr.back() == '\r' || addr.back() == ' '))
        addr.pop_back();

    auto arrow = addr.find("->");
    std::string local = (arrow == std::string::npos)
                            ? addr
                            : addr.substr(0, arrow);
    auto local_colon = local.rfind(':');
    std::string local_host = (local_colon == std::string::npos)
                                 ? local
                                 : local.substr(0, local_colon);
    const bool local_wildcard = (local_host == "*" || local_host.empty());
    if (!macos_parse_endpoint(local, e.local_ip, &e.ip_ver, &e.local_port,
                              type_ver))
        return false;

    if (arrow != std::string::npos)
    {
        std::string remote = addr.substr(arrow + 2);
        uint8_t remote_ver = 0;
        uint16_t remote_port = 0;
        if (macos_parse_endpoint(remote, e.remote_ip, &remote_ver,
                                 &remote_port, type_ver))
        {
            e.remote_port = remote_port;
            /* Keep the remote's parsed family: when lsof omitted TYPE and the
             * local side is "*", an explicit remote address is the only
             * family evidence we have. */
            if (type_ver == 0 && local_wildcard && remote_ver != 0)
                e.ip_ver = remote_ver;
        }
    }
    return true;
}

static std::vector<PortEntry> collect_ports_macos(uint8_t proto_filter)
{
    std::vector<PortEntry> out;
    DEBUG_PRINT("Collecting ports on macOS, filter=%d", proto_filter);

    // Use lsof with machine-readable output.  P gives the protocol (TCP/UDP),
    // T gives the TCP state (TST=...), t gives TYPE (IPv4/IPv6), and f
    // delimits each socket record.
    std::string cmd = "lsof -nP -F pctnPTf ";
    if (proto_filter == 0)
    {
        cmd += "-iTCP -sTCP:LISTEN";
    }
    else if (proto_filter == 1)
    {
        cmd += "-iUDP";
    }
    else
    {
        /* -sTCP:LISTEN would exclude UDP too (lsof applies the state
         * inclusion list to all network files), so list both protocols;
         * the T fields carry the real TCP state. */
        cmd += "-iTCP -iUDP";
    }
    cmd += " 2>/dev/null";

    FILE *fp = popen(cmd.c_str(), "r");
    if (!fp)
    {
        DEBUG_PRINT("Failed to run lsof");
        return out;
    }

    std::map<pid_t, std::vector<PortEntry>> entries_by_pid;

    char line[1024];
    pid_t current_pid = 0;
    std::string current_cmd;
    std::vector<PortEntry> file_entries;
    std::vector<std::string> file_names;
    uint8_t file_proto = 0;
    uint8_t file_state = PSTATE_UNKNOWN;
    uint8_t file_type = 0; /* 4 or 6 from lsof 't' (IPv4/IPv6) */
    bool file_has_proto = false;

    auto copy_process_name = [&](PortEntry &e) {
        memset(e.process, 0, sizeof(e.process));
        if (!current_cmd.empty())
        {
            strncpy(e.process, current_cmd.c_str(), sizeof(e.process) - 1);
            e.process[sizeof(e.process) - 1] = '\0';
        }
    };

    auto finalize_file = [&]() {
        for (const auto &e : file_entries)
        {
            if (current_pid > 0 && (e.proto == proto_filter || proto_filter == 2))
                entries_by_pid[current_pid].push_back(e);
        }
        file_entries.clear();
        file_names.clear();
    };

    while (fgets(line, sizeof(line), fp))
    {
        const char field = line[0];
        if (field == 'p')
        { // PID
            finalize_file();
            current_pid = (pid_t)atoi(line + 1);
            current_cmd.clear();
            file_proto = 0;
            file_state = PSTATE_UNKNOWN;
            file_type = 0;
            file_has_proto = false;
        }
        else if (field == 'c')
        { // Command
            current_cmd = line + 1;
            while (!current_cmd.empty() &&
                   (current_cmd.back() == '\n' || current_cmd.back() == '\r'))
                current_cmd.pop_back();
            for (auto &e : file_entries)
            {
                e.pid = (uint32_t)current_pid;
                copy_process_name(e);
            }
        }
        else if (field == 'f')
        { // New open file: flush the previous socket record
            finalize_file();
            file_proto = 0;
            file_state = PSTATE_UNKNOWN;
            file_type = 0;
            file_has_proto = false;
        }
        else if (field == 'n')
        { // Name (address:port): one record per socket
            PortEntry e = {};
            e.pid = (uint32_t)current_pid;
            e.proto = file_proto;
            e.state = (file_proto == 0 && file_state != PSTATE_UNKNOWN)
                          ? file_state
                          : PSTATE_UNKNOWN;
            copy_process_name(e);
            std::string raw = line + 1;
            if (macos_parse_address(raw, file_type, e))
            {
                file_entries.push_back(e);
                file_names.push_back(raw);
            }
        }
        else if (field == 't')
        { // Type: IPv4 / IPv6.  lsof prints "*" for both IPv4 and IPv6
          // wildcards, so the name alone cannot tell the address family.
            uint8_t ver = 0;
            if (strncmp(line + 1, "IPv4", 4) == 0)
                ver = 4;
            else if (strncmp(line + 1, "IPv6", 4) == 0)
                ver = 6;
            if (ver != 0 && ver != file_type)
            {
                file_type = ver;
                /* On lsof builds that emit t after n, re-parse each buffered
                 * name so a "*:port" endpoint picks up the real family. */
                for (size_t i = 0;
                     i < file_entries.size() && i < file_names.size(); i++)
                    macos_parse_address(file_names[i], file_type,
                                        file_entries[i]);
            }
        }
        else if (field == 'P')
        { // Protocol: TCP or UDP.  A repeated P without an f boundary marks
          // the next socket record on lsof builds that omit f.
            if (file_has_proto)
            {
                finalize_file();
                file_state = PSTATE_UNKNOWN;
                file_type = 0;
            }
            file_has_proto = true;
            file_proto = 0;
            if (strncmp(line + 1, "UDP", 3) == 0)
                file_proto = 1;
            for (auto &e : file_entries)
            {
                e.proto = file_proto;
                if (file_proto == 1)
                    e.state = PSTATE_UNKNOWN;
                else if (file_state != PSTATE_UNKNOWN)
                    e.state = file_state;
            }
        }
        else if (field == 'T')
        { // TCP state (TST=LISTEN / ESTABLISHED / ...); other TPI fields
          // (queues, options) also start with 'T' and must not clear it.
            uint8_t st = PSTATE_UNKNOWN;
            if (macos_parse_tcp_state_line(line + 1, &st))
            {
                file_state = st;
                for (auto &e : file_entries)
                {
                    if (e.proto == 0)
                        e.state = st;
                }
            }
        }
    }

    finalize_file();
    pclose(fp);

    // Collect all entries
    for (const auto &pair : entries_by_pid)
    {
        for (const auto &entry : pair.second)
        {
            out.push_back(entry);
        }
    }

    DEBUG_PRINT("Total collected entries: %zu", out.size());
    return out;
}
#endif

/* ────────────────────────────────────────────────────────────────
 * Unified collect_ports() dispatch
 * ────────────────────────────────────────────────────────────────
 * proto_filter: 0=TCP  1=UDP  2=ALL
 */
static std::vector<PortEntry> collect_ports(uint8_t proto_filter)
{
#ifdef _WIN32
    return collect_ports_windows(proto_filter);
#elif defined(__linux__)
    return collect_ports_linux(proto_filter);
#elif defined(__APPLE__)
    return collect_ports_macos(proto_filter);
#else
#warning "Unsupported platform for port collection"
    return {}; /* unsupported platform */
#endif
}

/* ════════════════════════════════════════════════════════════════
 * RECEIVER-SIDE SERVER
 * ════════════════════════════════════════════════════════════════ */

static ports_token_check_fn g_token_check = nullptr;

void ports_service_set_token_check(ports_token_check_fn fn)
{
    g_token_check = fn;
}

/* ─── 17083 监听启动状态（receiver 在发 ready 之前读取） ──────────
 * state: 0 = starting, 1 = listening, -1 = failed
 * stage: 0 = none, 1 = socket, 2 = winsock, 3 = bind, 4 = listen
 * error_code: 原生 errno / WSAGetLastError()，成功为 0。 */
#define PORTS_START_STAGE_SOCKET 1
#define PORTS_START_STAGE_WINSOCK 2
#define PORTS_START_STAGE_BIND 3
#define PORTS_START_STAGE_LISTEN 4

static std::atomic<int> g_start_state{0};
static std::atomic<int> g_start_stage{0};
static std::atomic<int> g_start_error{0};
static const uint16_t g_start_port = PORTS_SERVICE_PORT;

static void ports_set_startup_status(int state, int stage, int error)
{
    /* 先写 error/stage，再 release 写 state：读取方 acquire 后能看到完整结果。 */
    g_start_error.store(error, std::memory_order_relaxed);
    g_start_stage.store(stage, std::memory_order_relaxed);
    g_start_state.store(state, std::memory_order_release);
}

ports_startup_status ports_service_status(void)
{
    ports_startup_status st;
    st.state = g_start_state.load(std::memory_order_acquire);
    st.stage = g_start_stage.load(std::memory_order_relaxed);
    st.error_code = g_start_error.load(std::memory_order_relaxed);
    st.port = g_start_port;
    return st;
}

/* 17083 的令牌只在连接建立时校验一次；视频会话结束后接收端会清零全局令牌。
 * 因此每个请求边界都要复查，否则旧连接会带着上一会话的权限一直可用。
 * 未安装回调时保持 PORTS_MAIN 独立服务器的旧行为（不鉴权）。 */
static bool ports_token_live(const uint8_t token[32])
{
    if (!g_token_check || g_token_check(token, 32) != 0)
        return true;
    fprintf(stderr, "[PORTS-SVC] Session token revoked – closing\n");
    return false;
}

/* ─── Per-source admission control / worker tracking (17083) ──────
 * The token read happens before authentication, so a silent connection
 * must neither pin a worker nor block the accept loop.  Limit the auth
 * wait and bound concurrent sessions/connections per source address and
 * in total. */
static constexpr std::chrono::milliseconds PORTS_AUTH_TIMEOUT{2000};
static constexpr int PORTS_MAX_CLIENTS = 8;
static constexpr int PORTS_MAX_PER_SOURCE = 4;
static constexpr int PORTS_MAX_AUTH_PER_SOURCE = 2;
static constexpr double PORTS_RATE_BURST = 12.0;
static constexpr double PORTS_RATE_PER_SEC = 2.0;

struct PortsSourceState
{
    int active = 0; /* sessions from this source */
    int auth = 0;   /* sessions still reading/verifying the token */
    double tokens = PORTS_RATE_BURST;
    std::chrono::steady_clock::time_point last_refill{};
    std::chrono::steady_clock::time_point last_seen{};
};

struct PortsClientTracker
{
    std::mutex mtx;
    std::condition_variable cv;
    int active = 0; /* total active workers */
    std::map<uint32_t, PortsSourceState> sources;
};

/* Admission result; its destructor releases the slot exactly once. */
struct PortsClientSlot
{
    std::shared_ptr<PortsClientTracker> tracker;
    uint32_t source = 0;
    bool active = false;
    bool auth = false;

    PortsClientSlot() = default;
    PortsClientSlot(const PortsClientSlot &) = delete;
    PortsClientSlot &operator=(const PortsClientSlot &) = delete;
    PortsClientSlot(PortsClientSlot &&o) noexcept
        : tracker(std::move(o.tracker)), source(o.source),
          active(o.active), auth(o.auth)
    {
        o.active = false;
        o.auth = false;
    }

    void mark_authenticated()
    {
        if (!tracker || !auth)
            return;
        {
            std::lock_guard<std::mutex> lk(tracker->mtx);
            auto it = tracker->sources.find(source);
            if (it != tracker->sources.end() && it->second.auth > 0)
                it->second.auth--;
            auth = false;
        }
        tracker->cv.notify_all();
    }

    ~PortsClientSlot()
    {
        if (!active || !tracker)
            return;
        {
            std::lock_guard<std::mutex> lk(tracker->mtx);
            auto it = tracker->sources.find(source);
            if (it != tracker->sources.end())
            {
                if (auth && it->second.auth > 0)
                    it->second.auth--;
                if (it->second.active > 0)
                    it->second.active--;
                it->second.last_seen = std::chrono::steady_clock::now();
            }
            if (tracker->active > 0)
                tracker->active--;
        }
        tracker->cv.notify_all();
    }
};

static bool ports_admit_client(const std::shared_ptr<PortsClientTracker> &tracker,
                               uint32_t source, PortsClientSlot &slot)
{
    if (!tracker)
        return false;
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(tracker->mtx);
        if (tracker->active >= PORTS_MAX_CLIENTS)
            return false;
        if (tracker->sources.size() > 64)
        {
            for (auto it = tracker->sources.begin();
                 it != tracker->sources.end();)
            {
                if (it->second.active == 0 &&
                    now - it->second.last_seen > std::chrono::seconds(60))
                    it = tracker->sources.erase(it);
                else
                    ++it;
            }
        }
        auto inserted = tracker->sources.try_emplace(source);
        PortsSourceState &st = inserted.first->second;
        if (inserted.second)
        {
            st.tokens = PORTS_RATE_BURST;
            st.last_refill = now;
            st.last_seen = now;
        }
        const double elapsed =
            std::chrono::duration<double>(now - st.last_refill).count();
        st.tokens = std::min(PORTS_RATE_BURST,
                             st.tokens + elapsed * PORTS_RATE_PER_SEC);
        st.last_refill = now;
        st.last_seen = now;
        if (st.active >= PORTS_MAX_PER_SOURCE ||
            st.auth >= PORTS_MAX_AUTH_PER_SOURCE || st.tokens < 1.0)
            return false;
        st.tokens -= 1.0;
        st.active++;
        st.auth++;
        tracker->active++;
    }
    slot.tracker = tracker;
    slot.source = source;
    slot.active = true;
    slot.auth = true;
    return true;
}

static void ports_service_handle_client_impl(int client_sock,
                                             ports_stop_fn should_stop,
                                             PortsClientSlot *slot)
{
    uint8_t token[32] = {};
    if (g_token_check)
    {
        /* 17083 can list sockets and kill processes: it is only reachable with
         * the token of an authorized 17081 session.  The token is still
         * unauthenticated input, so use the short auth deadline. */
        if (recv_all_stop(client_sock, token, sizeof(token), should_stop,
                          PORTS_AUTH_TIMEOUT) < 0 ||
            !g_token_check(token, sizeof(token)))
        {
            fprintf(stderr, "[PORTS-SVC] Unauthorized client – closing\n");
            return;
        }
    }
    if (slot)
        slot->mark_authenticated();

    char client_ip[INET_ADDRSTRLEN] = "unknown";
    struct sockaddr_in addr;
    socklen_t addr_len = sizeof(addr);
    if (getpeername(client_sock, (struct sockaddr *)&addr, &addr_len) == 0)
    {
        inet_ntop(AF_INET, &addr.sin_addr, client_ip, sizeof(client_ip));
    }

    printf("[PORTS-SVC] Client connected from %s\n", client_ip);

    for (;;)
    {
        PortRequest req;
        memset(&req, 0, sizeof(req));

        if (should_stop && should_stop())
            break;

        /* 会话令牌可能已在上一会话结束时被清除：每个请求边界都复查。 */
        if (!ports_token_live(token))
            break;

        if (recv_all_stop(client_sock, &req, sizeof(req), should_stop) < 0)
        {
            DEBUG_PRINT("Client disconnected or recv failed");
            break;
        }

        if (!ports_token_live(token))
            break;

        uint32_t magic = ntohl(req.magic);
        if (magic != PORTS_MAGIC)
        {
            fprintf(stderr, "[PORTS-SVC] Bad magic from %s: expected 0x%X, got 0x%X\n",
                    client_ip, PORTS_MAGIC, magic);
            break;
        }

        uint8_t op = req.operation;
        printf("[PORTS-SVC] Request op=0x%02X from %s\n", op, client_ip);

        /* PING */
        if (op == PORTS_OP_PING)
        {
            if (!ports_token_live(token))
                break;
            PortResponse resp = {};
            resp.magic = htonl(PORTS_MAGIC);
            resp.status = 0;
            resp.operation = PORTS_OP_PING;
            if (send_all_stop(client_sock, &resp, sizeof(resp), should_stop) < 0)
                break;
            printf("[PORTS-SVC] Ping OK from %s\n", client_ip);
            continue;
        }

        /* Determine what to collect */
        uint8_t proto_filter = 2; /* ALL */
        if (op == PORTS_OP_LIST_TCP)
            proto_filter = 0;
        else if (op == PORTS_OP_LIST_UDP)
            proto_filter = 1;

        /* collect_ports() 开销较大，且结果只在授权仍有效时才有意义。 */
        if (!ports_token_live(token))
            break;

        auto entries = collect_ports(proto_filter);

        /* Filter by specific port if requested */
        if (op == PORTS_OP_GET_PORT || op == PORTS_OP_KILL_PORT)
        {
            uint16_t target = ntohs(req.target_port);
            std::vector<PortEntry> filtered;
            for (auto &e : entries)
            {
                if (e.local_port == target)
                {
                    filtered.push_back(e);
                }
            }
            entries = std::move(filtered);
            printf("[PORTS-SVC] Filtered to %zu entries for port %u\n",
                   entries.size(), target);
        }

        /* KILL: send SIGTERM to each process on that port */
        if (op == PORTS_OP_KILL_PORT)
        {
            /* 高风险操作：执行前再校验一次，不能依赖连接建立时的授权。 */
            if (!ports_token_live(token))
                break;

            bool killed = false;
            for (auto &e : entries)
            {
                if (e.pid > 0)
                {
#ifdef _WIN32
                    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, e.pid);
                    if (h)
                    {
                        TerminateProcess(h, 1);
                        CloseHandle(h);
                        killed = true;
                        printf("[PORTS-SVC] Terminated PID %u (%s) on port %u\n",
                               e.pid, e.process, e.local_port);
                    }
#else
                    int ret = kill((pid_t)e.pid, SIGTERM);
                    if (ret == 0)
                    {
                        killed = true;
                        printf("[PORTS-SVC] Sent SIGTERM to PID %u (%s) on port %u\n",
                               e.pid, e.process, e.local_port);
                    }
                    else
                    {
                        printf("[PORTS-SVC] Failed to kill PID %u: %s\n",
                               e.pid, strerror(errno));
                    }
#endif
                }
            }

            if (!ports_token_live(token))
                break;

            PortResponse resp = {};
            resp.magic = htonl(PORTS_MAGIC);
            resp.status = killed ? 0 : 1;
            resp.operation = op;
            resp.entry_count = 0;
            if (send_all_stop(client_sock, &resp, sizeof(resp), should_stop) < 0)
                break;
            continue;
        }

        /* Send response header for LIST/GET operations */
        if (!ports_token_live(token))
            break;

        PortResponse resp = {};
        resp.magic = htonl(PORTS_MAGIC);
        resp.status = 0;
        resp.operation = op;
        resp.entry_count = htonl((uint32_t)entries.size());

        if (send_all_stop(client_sock, &resp, sizeof(resp), should_stop) < 0)
        {
            DEBUG_PRINT("Failed to send response header");
            break;
        }

        /* Send entries */
        size_t sent = 0;
        for (auto &e : entries)
        {
            // Ensure strings are null-terminated
            e.process[sizeof(e.process) - 1] = '\0';
            e.cmdline[sizeof(e.cmdline) - 1] = '\0';

            if (send_all_stop(client_sock, &e, sizeof(e), should_stop) < 0)
            {
                DEBUG_PRINT("Failed to send entry %zu", sent);
                goto client_done;
            }
            sent++;
        }

        printf("[PORTS-SVC] Sent %zu entries for op=0x%02X to %s\n",
               entries.size(), op, client_ip);
        continue;

    client_done:
        break;
    }

    printf("[PORTS-SVC] Client %s disconnected\n", client_ip);
}

void ports_service_handle_client(int client_sock, ports_stop_fn should_stop)
{
    ports_service_handle_client_impl(client_sock, should_stop, nullptr);
}

void ports_service_run(ports_stop_fn should_stop)
{
    ports_set_startup_status(0, 0, 0);

#ifdef _WIN32
    {
        int winsock_error = 0;
        if (!ensure_winsock(&winsock_error))
        {
            ports_set_startup_status(-1, PORTS_START_STAGE_WINSOCK, winsock_error);
            return;
        }
    }

    SOCKET server = socket(AF_INET, SOCK_STREAM, 0);
    if (server == INVALID_SOCKET)
    {
        const int err = WSAGetLastError();
        fprintf(stderr, "[PORTS-SVC] socket() failed: %d\n", err);
        ports_set_startup_status(-1, PORTS_START_STAGE_SOCKET, err);
        return;
    }
#else
    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0)
    {
        const int err = errno;
        fprintf(stderr, "[PORTS-SVC] socket() failed: %s\n", strerror(err));
        ports_set_startup_status(-1, PORTS_START_STAGE_SOCKET, err);
        return;
    }

    // Ignore SIGPIPE on Unix
    signal(SIGPIPE, SIG_IGN);
#endif

#ifdef _WIN32
    /* Windows 的 SO_REUSEADDR 允许抢占已被监听的端口，端口被占用时 bind
     * 仍可能成功，启动结果就永远报不了失败；SO_EXCLUSIVEADDRUSE 才会让
     * 冲突时的 bind() 失败（WSAEADDRINUSE）。 */
    {
        int exclusive = 1;
        setsockopt(server, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   (const char *)&exclusive, sizeof(exclusive));
    }
#else
    int reuse = 1;
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR,
               (const char *)&reuse, sizeof(reuse));
#endif

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(PORTS_SERVICE_PORT);

    if (bind(server, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
#ifdef _WIN32
        const int err = WSAGetLastError();
        fprintf(stderr, "[PORTS-SVC] bind() failed on port %d: WSA error %d\n",
                PORTS_SERVICE_PORT, err);
#else
        const int err = errno;
        fprintf(stderr, "[PORTS-SVC] bind() failed on port %d: %s\n",
                PORTS_SERVICE_PORT, strerror(err));
#endif
#ifdef _WIN32
        closesocket(server);
#else
        close(server);
#endif
        ports_set_startup_status(-1, PORTS_START_STAGE_BIND, err);
        return;
    }

    if (listen(server, 10) < 0)
    {
#ifdef _WIN32
        const int err = WSAGetLastError();
        fprintf(stderr, "[PORTS-SVC] listen() failed: WSA error %d\n", err);
#else
        const int err = errno;
        fprintf(stderr, "[PORTS-SVC] listen() failed: %s\n", strerror(err));
#endif
#ifdef _WIN32
        closesocket(server);
#else
        close(server);
#endif
        ports_set_startup_status(-1, PORTS_START_STAGE_LISTEN, err);
        return;
    }

    ports_set_startup_status(1, 0, 0);
    printf("[PORTS-SVC] ✓ Port service listening on TCP %d\n", PORTS_SERVICE_PORT);
    printf("[PORTS-SVC] Press Ctrl+C to stop\n");

    auto tracker = std::make_shared<PortsClientTracker>();

    for (;;)
    {
        fd_set fds;
        struct timeval tv;
        int ready;

        if (should_stop && should_stop())
            break;

        FD_ZERO(&fds);
        PORTS_FD_SET(server, &fds);
        tv.tv_sec = 1;
        tv.tv_usec = 0;
#ifdef _WIN32
        ready = select(0, &fds, nullptr, nullptr, &tv);
#else
        ready = select((int)server + 1, &fds, nullptr, nullptr, &tv);
#endif
        if (ready < 0)
        {
#ifdef _WIN32
            if (WSAGetLastError() == WSAEINTR)
                continue;
#else
            if (errno == EINTR)
                continue;
#endif
            fprintf(stderr, "[PORTS-SVC] select() failed\n");
            break;
        }
        if (ready == 0)
            continue; /* timeout: re-check the stop flag */

        struct sockaddr_in ca = {};
#ifdef _WIN32
        int calen = sizeof(ca);
        SOCKET client = accept(server, (struct sockaddr *)&ca, &calen);
        if (client == INVALID_SOCKET)
        {
            if (should_stop && should_stop())
                break;
            if (WSAGetLastError() == WSAEINTR)
                continue;
            fprintf(stderr, "[PORTS-SVC] accept() failed: %d\n", WSAGetLastError());
            continue;
        }
#else
        socklen_t calen = sizeof(ca);
        int client = accept(server, (struct sockaddr *)&ca, &calen);
        if (client < 0)
        {
            if (should_stop && should_stop())
                break;
            if (errno == EINTR)
                continue;
            fprintf(stderr, "[PORTS-SVC] accept() failed: %s\n", strerror(errno));
            continue;
        }
#endif

        char source_ip[INET_ADDRSTRLEN] = "unknown";
        inet_ntop(AF_INET, &ca.sin_addr, source_ip, sizeof(source_ip));
        const uint32_t source_key = (uint32_t)ca.sin_addr.s_addr;

        PortsClientSlot slot;
        if (!ports_admit_client(tracker, source_key, slot))
        {
            fprintf(stderr,
                    "[PORTS-SVC] Rejected connection from %s (limit reached)\n",
                    source_ip);
#ifdef _WIN32
            closesocket(client);
#else
            close(client);
#endif
            continue;
        }

        printf("[PORTS-SVC] Connection from %s\n", source_ip);
        ports_set_nonblocking((int)client);

        // One worker thread per client, bounded by the admission limits.
#ifdef _WIN32
        try
        {
            std::thread client_thread(
                [client, should_stop, slot = std::move(slot)]() mutable
                {
                    ports_service_handle_client_impl((int)client, should_stop, &slot);
                    closesocket(client);
                });
            client_thread.detach();
        }
        catch (const std::system_error &)
        {
            closesocket(client);
        }
#else
        try
        {
            std::thread client_thread(
                [client, should_stop, slot = std::move(slot)]() mutable
                {
                    ports_service_handle_client_impl(client, should_stop, &slot);
                    close(client);
                });
            client_thread.detach();
        }
        catch (const std::system_error &)
        {
            close(client);
        }
#endif
    }

    {
        /* Detached workers must observe the stop flag before we return. */
        std::unique_lock<std::mutex> lk(tracker->mtx);
        if (!tracker->cv.wait_for(lk, std::chrono::seconds(2),
                                  [&tracker] { return tracker->active == 0; }))
        {
            fprintf(stderr,
                    "[PORTS-SVC] %d client worker(s) still active after 2 s; "
                    "exiting anyway\n",
                    tracker->active);
        }
    }
#ifdef _WIN32
    closesocket(server);
    WSACleanup();
#else
    close(server);
#endif
}

/* ════════════════════════════════════════════════════════════════
 * SENDER-SIDE CLIENT API
 * ════════════════════════════════════════════════════════════════ */

static int do_request(ports_sock_t sock,
                      uint8_t op,
                      uint16_t target_port,
                      PortEntry **out_entries,
                      uint32_t *out_count)
{
    PortRequest req = {};
    req.magic = htonl(PORTS_MAGIC);
    req.version = PORTS_VERSION;
    req.operation = op;
    req.target_port = htons(target_port);

    if (send_all((int)sock, &req, sizeof(req)) < 0)
    {
        fprintf(stderr, "[PORTS] Failed to send request\n");
        return -1;
    }

    PortResponse resp = {};
    if (recv_all((int)sock, &resp, sizeof(resp)) < 0)
    {
        fprintf(stderr, "[PORTS] Failed to receive response\n");
        return -1;
    }

    if (ntohl(resp.magic) != PORTS_MAGIC)
    {
        fprintf(stderr, "[PORTS] Invalid magic in response\n");
        return -1;
    }

    if (resp.status != 0)
    {
        fprintf(stderr, "[PORTS] Server returned error status %d\n", resp.status);
        return -1;
    }

    uint32_t count = ntohl(resp.entry_count);
    DEBUG_PRINT("Received response with %u entries", count);

    if (out_entries && out_count)
    {
        *out_count = count;
        if (count > 0)
        {
            *out_entries = (PortEntry *)calloc(count, sizeof(PortEntry));
            if (!*out_entries)
            {
                fprintf(stderr, "[PORTS] Memory allocation failed\n");
                return -1;
            }

            for (uint32_t i = 0; i < count; i++)
            {
                if (recv_all((int)sock, &(*out_entries)[i], sizeof(PortEntry)) < 0)
                {
                    fprintf(stderr, "[PORTS] Failed to receive entry %u\n", i);
                    free(*out_entries);
                    *out_entries = nullptr;
                    *out_count = 0;
                    return -1;
                }

                // Ensure null termination
                (*out_entries)[i].process[sizeof((*out_entries)[i].process) - 1] = '\0';
                (*out_entries)[i].cmdline[sizeof((*out_entries)[i].cmdline) - 1] = '\0';
            }
        }
        else
        {
            *out_entries = nullptr;
        }
    }

    return (int)count;
}

static bool ports_connect_bounded(ports_sock_t sock, const sockaddr_in &addr)
{
#ifdef _WIN32
    u_long one = 1;
    if (ioctlsocket(sock, FIONBIO, &one) != 0) return false;
#else
    if (sock >= FD_SETSIZE) return false;
    const int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0) return false;
#endif
    const int rc = connect(sock, (const sockaddr *)&addr, sizeof(addr));
    bool connected = rc == 0;
    bool pending = false;
    if (rc != 0) {
#ifdef _WIN32
        const int err = WSAGetLastError();
        pending = err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
#else
        pending = errno == EINPROGRESS;
#endif
    }
    if (pending) {
        fd_set wr, ex;
        FD_ZERO(&wr);
        FD_ZERO(&ex);
        FD_SET(sock, &wr);
        FD_SET(sock, &ex);
        timeval tv = {5, 0};
        if (select((int)sock + 1, nullptr, &wr, &ex, &tv) > 0 &&
            FD_ISSET(sock, &wr)) {
            int so_error = 0;
#ifdef _WIN32
            int len = sizeof(so_error);
#else
            socklen_t len = sizeof(so_error);
#endif
            connected = getsockopt(sock, SOL_SOCKET, SO_ERROR,
                                   (char *)&so_error, &len) == 0 && so_error == 0;
        }
    }
#ifdef _WIN32
    u_long zero = 0;
    ioctlsocket(sock, FIONBIO, &zero);
#else
    fcntl(sock, F_SETFL, flags);
#endif
    if (!connected) return false;
#ifdef _WIN32
    const DWORD timeout = 5000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof(timeout));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout, sizeof(timeout));
#else
    const timeval timeout = {5, 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#endif
    return true;
}

ports_sock_t ports_remote_connect(const char *receiver_ip,
                                  const uint8_t *token)
{
#ifdef _WIN32
    if (!ensure_winsock())
        return PORTS_INVALID_SOCK;

    SOCKET sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock == INVALID_SOCKET)
    {
        fprintf(stderr, "[PORTS] socket() failed: %d\n", WSAGetLastError());
        return PORTS_INVALID_SOCK;
    }
#else
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0)
    {
        fprintf(stderr, "[PORTS] socket() failed: %s\n", strerror(errno));
        return PORTS_INVALID_SOCK;
    }
#endif

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PORTS_SERVICE_PORT);

    if (inet_pton(AF_INET, receiver_ip, &addr.sin_addr) <= 0)
    {
        fprintf(stderr, "[PORTS] Invalid IP address: %s\n", receiver_ip);
#ifdef _WIN32
        closesocket(sock);
#else
        close(sock);
#endif
        return PORTS_INVALID_SOCK;
    }

    if (!ports_connect_bounded(sock, addr))
    {
        fprintf(stderr, "[PORTS] Could not connect to %s:%d (timeout or connection error)\n",
                receiver_ip, PORTS_SERVICE_PORT);
#ifdef _WIN32
        closesocket(sock);
#else
        close(sock);
#endif
        return PORTS_INVALID_SOCK;
    }

    /* Session token first (32 bytes); the service rejects a missing/wrong
     * token before it parses any request. */
    {
        uint8_t tok[32] = {};
        if (token)
            memcpy(tok, token, sizeof(tok));
        if (send_all((int)sock, tok, sizeof(tok)) < 0)
        {
            fprintf(stderr, "[PORTS] Failed to send session token\n");
#ifdef _WIN32
            closesocket(sock);
#else
            close(sock);
#endif
            return PORTS_INVALID_SOCK;
        }
    }

    /* Ping handshake */
    PortRequest ping = {};
    ping.magic = htonl(PORTS_MAGIC);
    ping.version = PORTS_VERSION;
    ping.operation = PORTS_OP_PING;

    if (send_all((int)sock, &ping, sizeof(ping)) < 0)
    {
        fprintf(stderr, "[PORTS] Failed to send ping\n");
#ifdef _WIN32
        closesocket(sock);
#else
        close(sock);
#endif
        return PORTS_INVALID_SOCK;
    }

    PortResponse pong = {};
    if (recv_all((int)sock, &pong, sizeof(pong)) < 0)
    {
        fprintf(stderr, "[PORTS] Failed to receive pong\n");
#ifdef _WIN32
        closesocket(sock);
#else
        close(sock);
#endif
        return PORTS_INVALID_SOCK;
    }

    if (ntohl(pong.magic) != PORTS_MAGIC || pong.status != 0)
    {
        fprintf(stderr, "[PORTS] Ping failed: invalid response\n");
#ifdef _WIN32
        closesocket(sock);
#else
        close(sock);
#endif
        return PORTS_INVALID_SOCK;
    }

    printf("[PORTS] ✓ Connected to %s:%d\n", receiver_ip, PORTS_SERVICE_PORT);
    return (ports_sock_t)sock;
}

int ports_remote_list_tcp(ports_sock_t sock,
                          PortEntry **entries, uint32_t *count)
{
    return do_request(sock, PORTS_OP_LIST_TCP, 0, entries, count);
}

int ports_remote_list_udp(ports_sock_t sock,
                          PortEntry **entries, uint32_t *count)
{
    return do_request(sock, PORTS_OP_LIST_UDP, 0, entries, count);
}

int ports_remote_list_all(ports_sock_t sock,
                          PortEntry **entries, uint32_t *count)
{
    return do_request(sock, PORTS_OP_LIST_ALL, 0, entries, count);
}

int ports_remote_get_port(ports_sock_t sock,
                          uint16_t port_num,
                          PortEntry **entries, uint32_t *count)
{
    return do_request(sock, PORTS_OP_GET_PORT, port_num, entries, count);
}

int ports_remote_kill_port(ports_sock_t sock, uint16_t port_num)
{
    int result = do_request(sock, PORTS_OP_KILL_PORT, port_num, nullptr, nullptr);
    return (result >= 0) ? 0 : -1;
}

void ports_free_entries(PortEntry *entries)
{
    if (entries)
    {
        free(entries);
    }
}

void ports_remote_disconnect(ports_sock_t sock)
{
    if (PORTS_SOCK_VALID(sock))
    {
#ifdef _WIN32
        closesocket(sock);
        WSACleanup();
#else
        close(sock);
#endif
        printf("[PORTS] Disconnected from receiver port service\n");
    }
}

/* ════════════════════════════════════════════════════════════════
 * C++ HELPERS  –  pretty printing
 * ════════════════════════════════════════════════════════════════ */

std::string ports_state_name(uint8_t s)
{
    switch (s)
    {
    case PSTATE_ESTABLISHED:
        return "ESTABLISHED";
    case PSTATE_SYN_SENT:
        return "SYN_SENT";
    case PSTATE_SYN_RECV:
        return "SYN_RECV";
    case PSTATE_FIN_WAIT1:
        return "FIN_WAIT1";
    case PSTATE_FIN_WAIT2:
        return "FIN_WAIT2";
    case PSTATE_TIME_WAIT:
        return "TIME_WAIT";
    case PSTATE_CLOSE:
        return "CLOSE";
    case PSTATE_CLOSE_WAIT:
        return "CLOSE_WAIT";
    case PSTATE_LAST_ACK:
        return "LAST_ACK";
    case PSTATE_LISTEN:
        return "LISTEN";
    case PSTATE_CLOSING:
        return "CLOSING";
    default:
        return "UNKNOWN";
    }
}

std::string ports_proto_name(uint8_t proto)
{
    return (proto == 0) ? "TCP" : "UDP";
}

static std::string ip_to_str(const uint8_t *ip, uint8_t ver)
{
    char buf[INET6_ADDRSTRLEN] = {};
    if (ver == 6)
    {
        inet_ntop(AF_INET6, ip, buf, sizeof(buf));
    }
    else
    {
        inet_ntop(AF_INET, ip, buf, sizeof(buf));
    }
    return buf;
}

std::string ports_entry_to_string(const PortEntry &e)
{
    std::ostringstream ss;

    std::string local = ip_to_str(e.local_ip, e.ip_ver) + ":" + std::to_string(e.local_port);
    std::string remote;

    if (e.remote_port == 0)
    {
        remote = "*:*";
    }
    else
    {
        remote = ip_to_str(e.remote_ip, e.ip_ver) + ":" + std::to_string(e.remote_port);
    }

    ss << std::left
       << std::setw(4) << ports_proto_name(e.proto)
       << std::setw(25) << local
       << std::setw(25) << remote
       << std::setw(14) << ports_state_name(e.state)
       << " PID=" << std::setw(7) << e.pid
       << " " << e.process;

    return ss.str();
}

/* ════════════════════════════════════════════════════════════════
 * MAIN FUNCTION (if compiled with -DPORTS_MAIN)
 * ════════════════════════════════════════════════════════════════ */

#ifdef PORTS_MAIN
/* Standalone CLI server: no external stop source, match historical
   "runs until killed" behaviour. */
extern "C" int ports_never_stop(void) { return 0; }

static void print_usage(const char *prog)
{
    fprintf(stderr, "Remote Port Inspection Tool\n");
    fprintf(stderr, "Usage:\n");
    fprintf(stderr, "  %s server [-v]                 # Run as service\n", prog);
    fprintf(stderr, "  %s client <ip> [port] [-v]     # Query remote ports\n", prog);
    fprintf(stderr, "  %s kill <ip> <port> [-v]       # Kill process on port\n", prog);
    fprintf(stderr, "  %s get <ip> <port> [-v]        # Get info for specific port\n", prog);
    fprintf(stderr, "\nOptions:\n");
    fprintf(stderr, "  -v    Enable verbose debug output\n");
}

int main(int argc, char *argv[])
{
    if (argc < 2)
    {
        print_usage(argv[0]);
        return 1;
    }

    // Check for verbose flag
    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "-v") == 0)
        {
            g_debug = true;
            // Remove the flag from arguments
            for (int j = i; j < argc - 1; j++)
            {
                argv[j] = argv[j + 1];
            }
            argc--;
            break;
        }
    }

    std::string cmd = argv[1];

    if (cmd == "server")
    {
        printf("Starting port inspection service on port %d...\n", PORTS_SERVICE_PORT);
        ports_service_run(ports_never_stop);
    }
    else if (cmd == "client" && argc >= 3)
    {
        const char *ip = argv[2];
        uint16_t port = (argc >= 4) ? (uint16_t)atoi(argv[3]) : 0;

        ports_sock_t sock = ports_remote_connect(ip, nullptr);
        if (sock == PORTS_INVALID_SOCK)
        {
            fprintf(stderr, "Failed to connect to %s\n", ip);
            return 1;
        }

        PortEntry *entries = nullptr;
        uint32_t count = 0;
        int result;

        if (port > 0)
        {
            printf("Querying port %d on %s...\n", port, ip);
            result = ports_remote_get_port(sock, port, &entries, &count);
        }
        else
        {
            printf("Querying all ports on %s...\n", ip);
            result = ports_remote_list_all(sock, &entries, &count);
        }

        if (result >= 0)
        {
            printf("\nFound %u port(s):\n", count);
            printf("%-4s %-25s %-25s %-14s %s\n",
                   "PROTO", "LOCAL", "REMOTE", "STATE", "PROCESS");
            printf("%s\n", std::string(80, '-').c_str());

            for (uint32_t i = 0; i < count; i++)
            {
                std::cout << ports_entry_to_string(entries[i]) << std::endl;
            }
            ports_free_entries(entries);
        }
        else
        {
            fprintf(stderr, "Failed to query ports\n");
        }

        ports_remote_disconnect(sock);
    }
    else if (cmd == "kill" && argc >= 4)
    {
        const char *ip = argv[2];
        uint16_t port = (uint16_t)atoi(argv[3]);

        printf("Attempting to kill process on port %d at %s...\n", port, ip);

        ports_sock_t sock = ports_remote_connect(ip, nullptr);
        if (sock == PORTS_INVALID_SOCK)
        {
            fprintf(stderr, "Failed to connect to %s\n", ip);
            return 1;
        }

        int result = ports_remote_kill_port(sock, port);
        if (result == 0)
        {
            printf("Kill command sent successfully\n");
        }
        else
        {
            fprintf(stderr, "Failed to kill process on port %d\n", port);
        }

        ports_remote_disconnect(sock);
    }
    else if (cmd == "get" && argc >= 4)
    {
        const char *ip = argv[2];
        uint16_t port = (uint16_t)atoi(argv[3]);

        ports_sock_t sock = ports_remote_connect(ip, nullptr);
        if (sock == PORTS_INVALID_SOCK)
        {
            fprintf(stderr, "Failed to connect to %s\n", ip);
            return 1;
        }

        PortEntry *entries = nullptr;
        uint32_t count = 0;
        int result = ports_remote_get_port(sock, port, &entries, &count);

        if (result >= 0)
        {
            if (count > 0)
            {
                printf("\nPort %d information:\n", port);
                printf("%-4s %-25s %-25s %-14s %s\n",
                       "PROTO", "LOCAL", "REMOTE", "STATE", "PROCESS");
                printf("%s\n", std::string(80, '-').c_str());

                for (uint32_t i = 0; i < count; i++)
                {
                    std::cout << ports_entry_to_string(entries[i]) << std::endl;
                }
            }
            else
            {
                printf("No process found listening on port %d\n", port);
            }
            ports_free_entries(entries);
        }
        else
        {
            fprintf(stderr, "Failed to query port %d\n", port);
        }

        ports_remote_disconnect(sock);
    }
    else
    {
        print_usage(argv[0]);
        return 1;
    }

    return 0;
}
#endif