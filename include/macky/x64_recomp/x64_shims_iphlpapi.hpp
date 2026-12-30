#pragma once

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace macky {

// One network card of the host, as the guest will see it.
struct X64NetAdapter {
    std::string bsd_name;      // "en0"
    std::string friendly;      // "Wi-Fi" (SCNetworkInterface localized name)
    uint32_t index = 0;        // if_nametoindex = Windows IfIndex
    uint32_t if_type = 6;      // MIB_IF_TYPE_ETHERNET 6, IF_TYPE_IEEE80211 71
    std::array<uint8_t, 6> mac{};
    uint32_t mtu = 1500;
    uint64_t speed_bps = 0;    // as the driver reports it (0 = unknown)
    bool up = false;           // link active (OperStatusUp)
    bool dhcp = false;
    struct V4 { std::array<uint8_t, 4> addr{}, mask{}; };
    struct V6 { std::array<uint8_t, 16> addr{}; uint8_t prefix = 64; };
    std::vector<V4> v4;
    std::vector<V6> v6;
    std::optional<std::array<uint8_t, 4>> gateway4; // default route through this card
    bool gateway_secondary = false;                 // another interface (a VPN, another card) holds the primary default route
};

struct X64NetworkSource {
    std::vector<X64NetAdapter> adapters; // physical cards only, no loopback, any order (sorted by index on use)
    // ARP cache (IPv4 -> MAC) for SendARP: answered from here, no packet is sent.
    std::vector<std::pair<std::array<uint8_t, 4>, std::array<uint8_t, 6>>> arp;
    // Interfaces (by index) with an on-link default route and no gateway: a full-tunnel VPN. They are not cards, but
    // their 0.0.0.0/0 row belongs in the route table: programs read "there is a default route" as "online".
    std::vector<uint32_t> tunnel_defaults;
};

// One IPv4 default route of a macOS routing dump (NET_RT_DUMP).
struct X64DefaultRoute {
    uint32_t ifindex = 0;
    bool scoped = false;                         // RTF_IFSCOPE: valid only for its interface, the primary is elsewhere
    std::optional<std::array<uint8_t, 4>> gateway; // empty = on-link (tunnel)
};
std::vector<X64DefaultRoute> ParseDefaultRoutes(const void* dump, size_t len);
// Puts the routes on the cards (gateway4 / gateway_secondary) and on tunnel_defaults.
void ApplyDefaultRoutes(X64NetworkSource& net, const std::vector<X64DefaultRoute>& routes);

// Reads the host: getifaddrs (AF_LINK / AF_INET / AF_INET6), SCNetworkInterface (name, type), SIOCGIFMEDIA
// (link state), the routing table (default gateway) and SCDynamicStore (DHCP). Ethernet, Wi-Fi and Thunderbolt
// Bridge only; loopback, utun, awdl, llw, anpi and the like are not network cards on Windows either.
X64NetworkSource QueryHostNetwork();

struct X64IpHelperOptions {
    std::optional<X64NetworkSource> source;             // tests inject a synthetic one
    std::optional<std::array<uint8_t, 16>> salt;        // tests inject; otherwise loaded / created at salt_path
    std::string salt_path;                              // default ~/Library/Application Support/MackyGames/net_id.salt
    std::function<void(const std::string&)> log;        // default: stderr; receives one masked line
};

/**
 * iphlpapi for PE32+ guests (x64_shims_iphlpapi.cpp): GetAdaptersInfo (IP_ADAPTER_INFO, 704 bytes on x64),
 * GetAdaptersAddresses (IP_ADAPTER_ADDRESSES_LH, 448 bytes), GetIpForwardTable (MIB_IPFORWARDROW, 56 bytes),
 * SendARP (the host's own addresses and its ARP cache; no packet sent) and ws2_32!inet_addr (pure parsing),
 * built from the Mac's real network cards (MAC, IPv4 / IPv6, mask, gateway). Nothing leaves the process.
 *  - AdapterName / NetworkGuid: a GUID = SHA-256(salt || MAC) truncated to 16 bytes. The salt is 16 random bytes
 *    generated once and stored (0600) in net_id.salt in the per-user state folder, so the GUID is stable across
 *    runs but cannot be reversed to the MAC. The guest does get the real MAC in Address (owner's decision).
 *  - Privacy: the single log line carries only the card types and masked values (MAC = first 3 bytes, IP = a.b.x.x);
 *    the MAC, IP and GUID never reach diagnostics, the shared cache or coverage.
 */
void RegisterX64IpHelperShims(X64HybridExecutor& ex, X64IpHelperOptions options = {});

// The per-user salt behind every stable identifier handed to a guest in place of a hardware one (network card and audio
// endpoint GUIDs): 16 random bytes, created once (0600). Empty path = the default net_id.salt.
std::array<uint8_t, 16> X64IdentitySalt(const std::string& path = {});

} // namespace macky
