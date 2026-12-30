/**
 * DISCOVER.H - SSDP ZERO-CONFIG DISCOVERY API
 */
#ifndef DISCOVER_H
#define DISCOVER_H

#include <atomic>
#include <functional>
#include <vector>
#include <string>

// Socket helper functions (declarations only)
bool initSockets();
void cleanupSockets();

struct DiscoveredDevice
{
    std::string ip_address;
    int tcp_port;
    std::string service_uuid;
    std::string location_url;
    /** SSDP NAME: header (hostname); empty → display falls back to ip. */
    std::string name;

    DiscoveredDevice(const std::string &ip, int port, const std::string &uuid = "")
        : ip_address(ip), tcp_port(port), service_uuid(uuid)
    {
        location_url = "http://" + ip + ":" + std::to_string(port) + "/";
    }

    std::string toString() const
    {
        return ip_address + ":" + std::to_string(tcp_port);
    }
};

struct DiscoveryOptions
{
    const std::atomic<bool> *cancelled = nullptr;
    std::function<void(const DiscoveredDevice &)> onDevice;
};

// timeout_seconds is the total scan budget, not a per-interface wait.
std::vector<DiscoveredDevice> discoverReceivers(
    int timeout_seconds = 5, const DiscoveryOptions &options = DiscoveryOptions{});
bool hasReceivers();
std::string listDevices(const std::vector<DiscoveredDevice> &devices);
std::string getLocalIPAddress();
/** All usable local IPv4 addresses (skips loopback/link-local). */
std::vector<std::string> listLocalIPv4();
/** Local IP of the interface the kernel would use to reach peer_ip (UDP connect + getsockname). */
std::string getLocalIPForPeer(const std::string &peer_ip);

/** Result of a non-blocking TCP reachability probe. */
enum class TcpProbeStatus {
    Connected,
    Refused,      /* peer answered, nothing listening on that port */
    Timeout,      /* no answer within the attempt deadline (lossy/asleep link) */
    Unreachable,  /* the stack reported no route / host down */
    Invalid,      /* bad address/port or local socket setup failure */
    Error,        /* unexpected local socket/select error */
    Cancelled,    /* the caller's cancel flag was raised during the wait */
};

/** One connection attempt against ip:port with its own deadline. The wait is
 * sliced so a non-null cancelled flag is noticed promptly. */
TcpProbeStatus probeTcpConnection(const std::string &ip, int port,
                                  int timeout_ms = 1500,
                                  const std::atomic<bool> *cancelled = nullptr);

/** Retries only Timeout results (Wi-Fi wake-up / packet-loss spikes); a
 * Refused or Unreachable verdict returns immediately. The defaults wait up to
 * ~7.5 s in total before reporting a timeout; a per-attempt deadline below
 * ~2.5 s would miss Windows' delayed ECONNREFUSED report on closed ports. */
TcpProbeStatus probeTcpConnectionWithRetry(const std::string &ip, int port,
                                           int attempt_timeout_ms = 2500,
                                           int attempts = 3,
                                           int retry_delay_ms = 0,
                                           const std::atomic<bool> *cancelled = nullptr);

/** Convenience wrapper preserved for callers that only need a yes/no result. */
bool testTcpConnection(const std::string &ip, int port, int timeout_ms = 1000);

#endif