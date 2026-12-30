// iphlpapi for PE32+ guests, built from the Mac's real network cards (see the header).

#include "macky/x64_recomp/x64_shims_iphlpapi.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <CoreFoundation/CoreFoundation.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/if_arp.h>
#include <net/route.h>
#include <netinet/if_ether.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>

namespace macky {

namespace {

using R = X64CpuState;

constexpr uint32_t kNoError = 0, kErrorInvalidParameter = 87, kErrorBufferOverflow = 111, kErrorInsufficientBuffer = 122,
                   kErrorNoData = 232;
constexpr uint32_t kIfTypeEthernet = 6, kIfTypeIeee80211 = 71;
constexpr uint16_t kWinAfInet = 2, kWinAfInet6 = 23; // Windows values, not the BSD ones

// ---- host query --------------------------------------------------------------------------------------

uint32_t TypeFromSc(CFStringRef t) {
    if (t && CFEqual(t, kSCNetworkInterfaceTypeIEEE80211)) return kIfTypeIeee80211;
    return kIfTypeEthernet;
}

std::string Utf8(CFStringRef s) {
    if (!s) return {};
    char buf[256];
    if (!CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8)) return {};
    return buf;
}

std::vector<X64DefaultRoute> HostDefaultRoutes() {
    int mib[6] = {CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_DUMP, 0};
    size_t len = 0;
    if (sysctl(mib, 6, nullptr, &len, nullptr, 0) != 0 || len == 0) return {};
    std::vector<char> buf(len);
    if (sysctl(mib, 6, buf.data(), &len, nullptr, 0) != 0) return {};
    return ParseDefaultRoutes(buf.data(), len);
}

// ARP cache (IPv4 -> MAC), from the routing socket (NET_RT_FLAGS + RTF_LLINFO): sockaddr_inarp then sockaddr_dl.
std::vector<std::pair<std::array<uint8_t, 4>, std::array<uint8_t, 6>>> ArpCache() {
    std::vector<std::pair<std::array<uint8_t, 4>, std::array<uint8_t, 6>>> out;
    int mib[6] = {CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_FLAGS, RTF_LLINFO};
    size_t len = 0;
    if (sysctl(mib, 6, nullptr, &len, nullptr, 0) != 0 || len == 0) return out;
    std::vector<char> buf(len);
    if (sysctl(mib, 6, buf.data(), &len, nullptr, 0) != 0) return out;
    for (size_t off = 0; off + sizeof(rt_msghdr) <= len;) {
        const auto* rtm = reinterpret_cast<const rt_msghdr*>(&buf[off]);
        if (rtm->rtm_msglen == 0) break;
        const auto* sin = reinterpret_cast<const sockaddr_inarp*>(rtm + 1);
        if (rtm->rtm_addrs & RTA_GATEWAY && sin->sin_family == AF_INET) {
            const auto* dl = reinterpret_cast<const sockaddr_dl*>(reinterpret_cast<const char*>(sin) + ((sin->sin_len + 3) & ~3u));
            if (dl->sdl_family == AF_LINK && dl->sdl_alen == 6) {
                std::array<uint8_t, 4> ip;
                std::array<uint8_t, 6> mac;
                std::memcpy(ip.data(), &sin->sin_addr, 4);
                std::memcpy(mac.data(), LLADDR(dl), 6);
                out.emplace_back(ip, mac);
            }
        }
        off += rtm->rtm_msglen;
    }
    return out;
}

bool LinkActive(const std::string& name, bool fallback) {
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return fallback;
    ifmediareq m{};
    strlcpy(m.ifm_name, name.c_str(), sizeof m.ifm_name);
    const bool ok = ioctl(s, SIOCGIFMEDIA, &m) == 0;
    close(s);
    if (!ok || !(m.ifm_status & IFM_AVALID)) return fallback;
    return (m.ifm_status & IFM_ACTIVE) != 0;
}

bool DhcpFor(SCDynamicStoreRef store, const std::string& bsd) {
    if (!store) return false;
    const std::string key = "State:/Network/Interface/" + bsd + "/IPv4";
    CFStringRef k = CFStringCreateWithCString(nullptr, key.c_str(), kCFStringEncodingUTF8);
    CFPropertyListRef v = SCDynamicStoreCopyValue(store, k);
    CFRelease(k);
    bool dhcp = false;
    if (v && CFGetTypeID(v) == CFDictionaryGetTypeID()) {
        auto sid = static_cast<CFStringRef>(CFDictionaryGetValue(static_cast<CFDictionaryRef>(v), CFSTR("ServiceID")));
        if (sid) {
            const std::string k2 = "State:/Network/Service/" + Utf8(sid) + "/DHCP";
            CFStringRef kk = CFStringCreateWithCString(nullptr, k2.c_str(), kCFStringEncodingUTF8);
            CFPropertyListRef d = SCDynamicStoreCopyValue(store, kk);
            CFRelease(kk);
            dhcp = d != nullptr;
            if (d) CFRelease(d);
        }
    }
    if (v) CFRelease(v);
    return dhcp;
}

} // namespace

std::vector<X64DefaultRoute> ParseDefaultRoutes(const void* dump, size_t len) {
    std::vector<X64DefaultRoute> out;
    const char* buf = static_cast<const char*>(dump);
    for (size_t off = 0; off + sizeof(rt_msghdr) <= len;) {
        const auto* rtm = reinterpret_cast<const rt_msghdr*>(buf + off);
        if (rtm->rtm_msglen < sizeof(rt_msghdr) || off + rtm->rtm_msglen > len) break;
        const char* end = buf + off + rtm->rtm_msglen;
        off += rtm->rtm_msglen;
        if (!(rtm->rtm_flags & RTF_UP) || (rtm->rtm_flags & (RTF_REJECT | RTF_BLACKHOLE))) continue;
        const char* p = reinterpret_cast<const char*>(rtm + 1);
        const sockaddr* sa[RTAX_MAX] = {};
        for (int i = 0; i < RTAX_MAX && p < end; ++i) {
            if (!(rtm->rtm_addrs & (1 << i))) continue;
            const auto* s = reinterpret_cast<const sockaddr*>(p);
            sa[i] = s;
            const size_t l = s->sa_len ? s->sa_len : 4;
            p += (l + 3) & ~size_t(3);
        }
        const auto* dst = reinterpret_cast<const sockaddr_in*>(sa[RTAX_DST]);
        const auto* gw = reinterpret_cast<const sockaddr_in*>(sa[RTAX_GATEWAY]);
        const auto* mask = reinterpret_cast<const sockaddr_in*>(sa[RTAX_NETMASK]);
        if (!dst || dst->sin_family != AF_INET || dst->sin_addr.s_addr != 0) continue;
        if (mask && mask->sin_len > 4 && mask->sin_addr.s_addr != 0) continue;
        X64DefaultRoute r;
        r.ifindex = rtm->rtm_index;
        r.scoped = (rtm->rtm_flags & RTF_IFSCOPE) != 0;
        if (rtm->rtm_flags & RTF_GATEWAY) {
            if (!gw || gw->sin_family != AF_INET) continue;
            r.gateway.emplace();
            std::memcpy(r.gateway->data(), &gw->sin_addr, 4);
        }
        out.push_back(r);
    }
    return out;
}

// macOS keeps one unscoped default route, the primary, and one RTF_IFSCOPE default per other connected interface. Windows
// lists every one of them as 0.0.0.0/0 and picks by metric. With a full-tunnel VPN the primary is the tunnel's on-link
// route and the card's own is scoped, so taking only unscoped routes with a gateway leaves the table with no default.
void ApplyDefaultRoutes(X64NetworkSource& net, const std::vector<X64DefaultRoute>& routes) {
    for (const bool scoped : {false, true})
        for (const X64DefaultRoute& r : routes) {
            if (r.scoped != scoped) continue;
            X64NetAdapter* card = nullptr;
            for (auto& a : net.adapters)
                if (a.index == r.ifindex) card = &a;
            if (card) {
                if (!r.gateway || card->gateway4) continue;
                card->gateway4 = r.gateway;
                card->gateway_secondary = scoped;
            } else if (!r.gateway && !scoped &&
                       std::find(net.tunnel_defaults.begin(), net.tunnel_defaults.end(), r.ifindex) == net.tunnel_defaults.end()) {
                net.tunnel_defaults.push_back(r.ifindex);
            }
        }
}

X64NetworkSource QueryHostNetwork() {
    X64NetworkSource src;
    std::map<std::string, X64NetAdapter> cards;

    // Hardware cards and their type / name from SystemConfiguration.
    if (CFArrayRef all = SCNetworkInterfaceCopyAll()) {
        for (CFIndex i = 0; i < CFArrayGetCount(all); ++i) {
            auto itf = static_cast<SCNetworkInterfaceRef>(const_cast<void*>(CFArrayGetValueAtIndex(all, i)));
            CFStringRef type = SCNetworkInterfaceGetInterfaceType(itf);
            const bool ok = type && (CFEqual(type, kSCNetworkInterfaceTypeEthernet) || CFEqual(type, kSCNetworkInterfaceTypeIEEE80211) ||
                                     CFEqual(type, CFSTR("Bridge")));
            const std::string bsd = Utf8(SCNetworkInterfaceGetBSDName(itf));
            if (!ok || bsd.empty()) continue;
            X64NetAdapter a;
            a.bsd_name = bsd;
            a.friendly = Utf8(SCNetworkInterfaceGetLocalizedDisplayName(itf));
            if (a.friendly.empty()) a.friendly = bsd;
            a.if_type = TypeFromSc(type);
            a.index = if_nametoindex(bsd.c_str());
            if (a.index) cards[bsd] = std::move(a);
        }
        CFRelease(all);
    }

    ifaddrs* head = nullptr;
    if (getifaddrs(&head) == 0) {
        for (ifaddrs* p = head; p; p = p->ifa_next) {
            if (!p->ifa_addr || !p->ifa_name) continue;
            auto it = cards.find(p->ifa_name);
            if (it == cards.end()) continue;
            X64NetAdapter& a = it->second;
            if (p->ifa_addr->sa_family == AF_LINK) {
                const auto* dl = reinterpret_cast<const sockaddr_dl*>(p->ifa_addr);
                if (dl->sdl_alen == 6) std::memcpy(a.mac.data(), LLADDR(dl), 6);
                if (p->ifa_data) {
                    const auto* d = static_cast<const if_data*>(p->ifa_data);
                    a.mtu = d->ifi_mtu ? d->ifi_mtu : a.mtu;
                    a.speed_bps = d->ifi_baudrate;
                }
            } else if (p->ifa_addr->sa_family == AF_INET && p->ifa_netmask) {
                X64NetAdapter::V4 v;
                std::memcpy(v.addr.data(), &reinterpret_cast<const sockaddr_in*>(p->ifa_addr)->sin_addr, 4);
                std::memcpy(v.mask.data(), &reinterpret_cast<const sockaddr_in*>(p->ifa_netmask)->sin_addr, 4);
                a.v4.push_back(v);
            } else if (p->ifa_addr->sa_family == AF_INET6 && p->ifa_netmask) {
                X64NetAdapter::V6 v;
                std::memcpy(v.addr.data(), &reinterpret_cast<const sockaddr_in6*>(p->ifa_addr)->sin6_addr, 16);
                if (v.addr[0] == 0xfe && (v.addr[1] & 0xc0) == 0x80) v.addr[2] = v.addr[3] = 0; // KAME-embedded scope
                const auto* m = reinterpret_cast<const sockaddr_in6*>(p->ifa_netmask);
                int bits = 0;
                for (int i = 0; i < 16; ++i) bits += __builtin_popcount(m->sin6_addr.s6_addr[i]);
                v.prefix = static_cast<uint8_t>(bits);
                a.v6.push_back(v);
            }
        }
        freeifaddrs(head);
    }

    SCDynamicStoreRef store = SCDynamicStoreCreate(nullptr, CFSTR("macky-iphlpapi"), nullptr, nullptr);
    for (auto& kv : cards) {
        X64NetAdapter& a = kv.second;
        bool zero_mac = true;
        for (uint8_t b : a.mac) zero_mac = zero_mac && b == 0;
        if (zero_mac) continue; // no hardware address: not a card
        a.up = LinkActive(a.bsd_name, !a.v4.empty());
        a.dhcp = DhcpFor(store, a.bsd_name);
        src.adapters.push_back(std::move(a));
    }
    if (store) CFRelease(store);
    ApplyDefaultRoutes(src, HostDefaultRoutes());
    src.arp = ArpCache();
    return src;
}

namespace {

// ---- identity / privacy --------------------------------------------------------------------------------

std::string SaltPath(const std::string& given) {
    if (!given.empty()) return given;
    const char* home = std::getenv("HOME");
    return std::string(home ? home : ".") + "/Library/Application Support/MackyGames/net_id.salt";
}

std::array<uint8_t, 16> LoadOrCreateSalt(const std::string& path) {
    std::array<uint8_t, 16> salt{};
    {
        std::ifstream in(path);
        std::string hex;
        if (in >> hex && hex.size() == 32) {
            bool ok = true;
            for (int i = 0; i < 16 && ok; ++i) {
                unsigned v = 0;
                ok = std::sscanf(hex.c_str() + 2 * i, "%2x", &v) == 1;
                salt[i] = static_cast<uint8_t>(v);
            }
            if (ok) return salt;
        }
    }
    arc4random_buf(salt.data(), salt.size());
    // Create the folder chain (0700) and write the file 0600.
    for (size_t i = 1; i < path.size(); ++i)
        if (path[i] == '/') mkdir(path.substr(0, i).c_str(), 0700);
    char hex[33];
    for (int i = 0; i < 16; ++i) std::snprintf(hex + 2 * i, 3, "%02x", salt[i]);
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        (void)!write(fd, hex, 32);
        close(fd);
    }
    return salt;
}

} // namespace

std::array<uint8_t, 16> X64IdentitySalt(const std::string& path) { return LoadOrCreateSalt(SaltPath(path)); }

namespace {

// GUID = SHA-256(salt || MAC)[0..16], RFC 4122 version / variant bits set, formatted {8-4-4-4-12} upper case.
std::string AdapterGuid(const std::array<uint8_t, 16>& salt, const X64NetAdapter& a) {
    uint8_t in[16 + 6];
    std::memcpy(in, salt.data(), 16);
    std::memcpy(in + 16, a.mac.data(), 6);
    uint8_t d[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(in, sizeof in, d);
    d[6] = (d[6] & 0x0F) | 0x40;
    d[8] = (d[8] & 0x3F) | 0x80;
    char s[48];
    std::snprintf(s, sizeof s, "{%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X}", d[0], d[1], d[2], d[3], d[4],
                  d[5], d[6], d[7], d[8], d[9], d[10], d[11], d[12], d[13], d[14], d[15]);
    return s;
}

std::string Ip4(const std::array<uint8_t, 4>& a) {
    char s[20];
    std::snprintf(s, sizeof s, "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
    return s;
}

// The log line: card types and masked values only (MAC = OUI, IP = a.b.x.x).
std::string MaskedLine(const std::vector<const X64NetAdapter*>& cards) {
    std::ostringstream o;
    o << "[iphlpapi] " << cards.size() << " network card(s) reported:";
    for (const X64NetAdapter* a : cards) {
        char oui[16];
        std::snprintf(oui, sizeof oui, "%02x:%02x:%02x", a->mac[0], a->mac[1], a->mac[2]);
        o << " " << (a->if_type == kIfTypeIeee80211 ? "wifi" : "ethernet") << "(oui=" << oui << ":xx:xx:xx";
        if (!a->v4.empty()) o << ", ip=" << unsigned(a->v4[0].addr[0]) << "." << unsigned(a->v4[0].addr[1]) << ".x.x";
        o << ")";
    }
    return o.str();
}

// ---- layout builders ----------------------------------------------------------------------------------

struct Blob {
    std::vector<uint8_t> b;
    size_t Alloc(size_t n, size_t align = 8) {
        b.resize((b.size() + align - 1) & ~(align - 1), 0);
        b.resize(b.size() + n, 0);
        return b.size() - n;
    }
    template <class T> void Put(size_t at, T v) { std::memcpy(&b[at], &v, sizeof(T)); }
    void PutStr(size_t at, const std::string& s, size_t cap) { std::memcpy(&b[at], s.c_str(), std::min(s.size(), cap - 1)); }
};

constexpr size_t kAdapterInfoSize = 704, kIpAddrStringSize = 48, kAdapterAddressesSize = 448, kUnicastSize = 64, kForwardRow = 56;

void PutIpAddrString(Blob& o, size_t at, uint64_t next, const std::string& ip, const std::string& mask, uint32_t ctx) {
    o.Put<uint64_t>(at, next);
    o.PutStr(at + 8, ip, 16);
    o.PutStr(at + 24, mask, 16);
    o.Put<uint32_t>(at + 40, ctx);
}

// IP_ADAPTER_INFO list. Offsets (x64): Next 0, ComboIndex 8, AdapterName[260] 12, Description[132] 272, AddressLength 404,
// Address[8] 408, Index 416, Type 420, DhcpEnabled 424, CurrentIpAddress 432, IpAddressList 440, GatewayList 488,
// DhcpServer 536, HaveWins 584, PrimaryWinsServer 592, SecondaryWinsServer 640, LeaseObtained 688, LeaseExpires 696.
Blob BuildAdapterInfo(uint64_t base, const std::vector<const X64NetAdapter*>& cards, const std::array<uint8_t, 16>& salt) {
    Blob o;
    const size_t n = cards.size();
    o.Alloc(n * kAdapterInfoSize);
    for (size_t i = 0; i < n; ++i) {
        const X64NetAdapter& a = *cards[i];
        const size_t at = i * kAdapterInfoSize;
        o.Put<uint64_t>(at, i + 1 < n ? base + (i + 1) * kAdapterInfoSize : 0);
        o.Put<uint32_t>(at + 8, a.index);
        o.PutStr(at + 12, AdapterGuid(salt, a), 260);
        o.PutStr(at + 272, a.friendly, 132);
        o.Put<uint32_t>(at + 404, 6);
        std::memcpy(&o.b[at + 408], a.mac.data(), 6);
        o.Put<uint32_t>(at + 416, a.index);
        o.Put<uint32_t>(at + 420, a.if_type);
        o.Put<uint32_t>(at + 424, a.dhcp ? 1 : 0);
        // IpAddressList: the head is inline, the rest chained after the adapters.
        const size_t head = at + 440;
        if (a.v4.empty()) {
            PutIpAddrString(o, head, 0, "0.0.0.0", "0.0.0.0", 0);
        } else {
            size_t cur = head;
            for (size_t k = 0; k < a.v4.size(); ++k) {
                size_t next_at = 0;
                if (k + 1 < a.v4.size()) next_at = o.Alloc(kIpAddrStringSize);
                PutIpAddrString(o, cur, next_at ? base + next_at : 0, Ip4(a.v4[k].addr), Ip4(a.v4[k].mask), a.index * 16 + static_cast<uint32_t>(k));
                cur = next_at;
            }
        }
        if (a.gateway4) PutIpAddrString(o, at + 488, 0, Ip4(*a.gateway4), "0.0.0.0", 0);
        // DhcpServer, wins: empty strings (not known from the host).
    }
    return o;
}

// sockaddr_in (16) / sockaddr_in6 (28) with Windows family values.
size_t PutSockaddr4(Blob& o, const std::array<uint8_t, 4>& a) {
    const size_t at = o.Alloc(16, 4);
    o.Put<uint16_t>(at, kWinAfInet);
    std::memcpy(&o.b[at + 4], a.data(), 4);
    return at;
}
size_t PutSockaddr6(Blob& o, const std::array<uint8_t, 16>& a, uint32_t scope) {
    const size_t at = o.Alloc(28, 4);
    o.Put<uint16_t>(at, kWinAfInet6);
    std::memcpy(&o.b[at + 8], a.data(), 16);
    o.Put<uint32_t>(at + 24, scope);
    return at;
}

constexpr uint32_t kFamUnspec = 0, kGaaSkipUnicast = 0x1, kGaaSkipFriendlyName = 0x20, kGaaIncludeGateways = 0x80;
constexpr uint32_t kFlagDhcp = 0x4, kFlagIpv4 = 0x80, kFlagIpv6 = 0x100;

// IP_ADAPTER_ADDRESSES_LH (448 bytes). See the offsets inline.
Blob BuildAdapterAddresses(uint64_t base, const std::vector<const X64NetAdapter*>& cards, const std::array<uint8_t, 16>& salt,
                           uint32_t family, uint32_t flags) {
    Blob o;
    const size_t n = cards.size();
    std::vector<size_t> rec(n);
    for (size_t i = 0; i < n; ++i) rec[i] = o.Alloc(kAdapterAddressesSize);
    for (size_t i = 0; i < n; ++i) {
        const X64NetAdapter& a = *cards[i];
        const size_t at = rec[i];
        o.Put<uint32_t>(at, static_cast<uint32_t>(kAdapterAddressesSize));
        o.Put<uint32_t>(at + 4, a.index);
        o.Put<uint64_t>(at + 8, i + 1 < n ? base + rec[i + 1] : 0);
        const std::string guid = AdapterGuid(salt, a);
        size_t s = o.Alloc(guid.size() + 1, 1);
        o.PutStr(s, guid, guid.size() + 1);
        o.Put<uint64_t>(at + 16, base + s);
        // Unicast list.
        if (!(flags & kGaaSkipUnicast)) {
            std::vector<size_t> ua;
            auto add = [&](size_t sa, size_t len, uint8_t prefix) {
                const size_t u = o.Alloc(kUnicastSize);
                o.Put<uint32_t>(u, static_cast<uint32_t>(kUnicastSize));
                o.Put<uint32_t>(u + 4, 1); // Flags: IP_ADAPTER_ADDRESS_DNS_ELIGIBLE
                o.Put<uint64_t>(u + 16, base + sa);
                o.Put<int32_t>(u + 24, static_cast<int32_t>(len));
                o.Put<uint32_t>(u + 32, a.dhcp ? 3 : 1); // PrefixOrigin: Dhcp / Manual
                o.Put<uint32_t>(u + 36, a.dhcp ? 3 : 1);
                o.Put<uint32_t>(u + 40, 4);              // DadState: IpDadStatePreferred
                o.Put<uint32_t>(u + 44, 0xFFFFFFFF);
                o.Put<uint32_t>(u + 48, 0xFFFFFFFF);
                o.Put<uint8_t>(u + 56, prefix);
                ua.push_back(u);
            };
            if (family == kFamUnspec || family == kWinAfInet)
                for (const auto& v : a.v4) {
                    uint8_t bits = 0;
                    for (uint8_t m : v.mask) bits += static_cast<uint8_t>(__builtin_popcount(m));
                    add(PutSockaddr4(o, v.addr), 16, bits);
                }
            if (family == kFamUnspec || family == kWinAfInet6)
                for (const auto& v : a.v6) add(PutSockaddr6(o, v.addr, (v.addr[0] == 0xfe && (v.addr[1] & 0xc0) == 0x80) ? a.index : 0), 28, v.prefix);
            for (size_t k = 0; k + 1 < ua.size(); ++k) o.Put<uint64_t>(ua[k] + 8, base + ua[k + 1]);
            if (!ua.empty()) o.Put<uint64_t>(at + 24, base + ua[0]);
        }
        // Description / FriendlyName (UTF-16, decoded from UTF-8: SystemConfiguration names are localized).
        auto utf16 = [&](const std::string& str) {
            std::vector<uint16_t> u;
            for (size_t k = 0; k < str.size();) {
                const uint8_t c = static_cast<uint8_t>(str[k]);
                uint32_t cp = c;
                size_t len = 1;
                if (c >= 0xF0 && k + 3 < str.size()) { cp = ((c & 7u) << 18) | ((str[k + 1] & 0x3Fu) << 12) | ((str[k + 2] & 0x3Fu) << 6) | (str[k + 3] & 0x3Fu); len = 4; }
                else if (c >= 0xE0 && k + 2 < str.size()) { cp = ((c & 15u) << 12) | ((str[k + 1] & 0x3Fu) << 6) | (str[k + 2] & 0x3Fu); len = 3; }
                else if (c >= 0xC0 && k + 1 < str.size()) { cp = ((c & 31u) << 6) | (str[k + 1] & 0x3Fu); len = 2; }
                k += len;
                if (cp >= 0x10000) { cp -= 0x10000; u.push_back(static_cast<uint16_t>(0xD800 + (cp >> 10))); u.push_back(static_cast<uint16_t>(0xDC00 + (cp & 0x3FF))); }
                else u.push_back(static_cast<uint16_t>(cp));
            }
            const size_t w = o.Alloc((u.size() + 1) * 2, 2);
            for (size_t k = 0; k < u.size(); ++k) o.Put<uint16_t>(w + 2 * k, u[k]);
            return w;
        };
        const size_t dns = o.Alloc(2, 2); // DnsSuffix: empty string
        o.Put<uint64_t>(at + 56, base + dns);
        o.Put<uint64_t>(at + 64, base + utf16(a.friendly));
        if (!(flags & kGaaSkipFriendlyName)) o.Put<uint64_t>(at + 72, base + utf16(a.friendly));
        std::memcpy(&o.b[at + 80], a.mac.data(), 6);
        o.Put<uint32_t>(at + 88, 6);
        o.Put<uint32_t>(at + 92, (a.dhcp ? kFlagDhcp : 0) | (a.v4.empty() ? 0 : kFlagIpv4) | (a.v6.empty() ? 0 : kFlagIpv6));
        o.Put<uint32_t>(at + 96, a.mtu);
        o.Put<uint32_t>(at + 100, a.if_type);
        o.Put<uint32_t>(at + 104, a.up ? 1 : 2); // IfOperStatusUp / Down
        o.Put<uint32_t>(at + 108, a.v6.empty() ? 0 : a.index);
        o.Put<uint64_t>(at + 184, a.speed_bps);
        o.Put<uint64_t>(at + 192, a.speed_bps);
        if ((flags & kGaaIncludeGateways) && a.gateway4 && (family == kFamUnspec || family == kWinAfInet)) {
            const size_t sa = PutSockaddr4(o, *a.gateway4);
            const size_t g = o.Alloc(32);
            o.Put<uint32_t>(g, 32);
            o.Put<uint64_t>(g + 16, base + sa);
            o.Put<int32_t>(g + 24, 16);
            o.Put<uint64_t>(at + 208, base + g);
        }
        o.Put<uint32_t>(at + 216, 25); // Ipv4Metric
        o.Put<uint32_t>(at + 220, 25);
        o.Put<uint32_t>(at + 248, 1); // CompartmentId
        o.Put<uint32_t>(at + 268, a.up ? 1 : 0); // ConnectionType: NET_IF_CONNECTION_DEDICATED
        o.Put<uint32_t>(at + 272, 0);            // TunnelType: none
    }
    return o;
}

// MIB_IPFORWARDTABLE: dwNumEntries + MIB_IPFORWARDROW[56]: default routes and the directly connected networks. A VPN's
// on-link default goes after the ones with a gateway: a caller that takes the first default row gets a real gateway,
// and one that compares metrics finds the tunnel, as on Windows.
std::vector<uint8_t> BuildForwardTable(const std::vector<const X64NetAdapter*>& cards, const std::vector<uint32_t>& tunnel_defaults) {
    struct Row { uint32_t dest, mask, next, ifidx, type, metric; };
    auto be = [](const std::array<uint8_t, 4>& a) { uint32_t v; std::memcpy(&v, a.data(), 4); return v; }; // wire order, as Windows
    std::vector<Row> rows;
    for (const X64NetAdapter* a : cards) {
        for (const auto& v : a->v4) {
            const uint32_t addr = be(v.addr), mask = be(v.mask);
            rows.push_back({addr & mask, mask, 0, a->index, 3, 281});
        }
        if (a->gateway4) rows.push_back({0, 0, be(*a->gateway4), a->index, 4, a->gateway_secondary ? 50u : 25u});
    }
    for (const uint32_t idx : tunnel_defaults) rows.push_back({0, 0, 0, idx, 3, 5});
    std::stable_sort(rows.begin(), rows.end(), [](const Row& x, const Row& y) {
        const uint32_t xd = __builtin_bswap32(x.dest), yd = __builtin_bswap32(y.dest);
        return xd != yd ? xd < yd : __builtin_bswap32(x.mask) > __builtin_bswap32(y.mask);
    });
    std::vector<uint8_t> out(4 + rows.size() * kForwardRow, 0);
    const uint32_t cnt = static_cast<uint32_t>(rows.size());
    std::memcpy(out.data(), &cnt, 4);
    for (size_t i = 0; i < rows.size(); ++i) {
        uint32_t f[14] = {rows[i].dest, rows[i].mask, 0, rows[i].next, rows[i].ifidx, rows[i].type, rows[i].next ? 3u : 2u /*NETMGMT / LOCAL*/,
                          0, 0, rows[i].metric, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF};
        std::memcpy(&out[4 + i * kForwardRow], f, sizeof f);
    }
    return out;
}

struct State {
    std::mutex mu;
    X64NetworkSource net;
    std::array<uint8_t, 16> salt{};
    std::function<void(const std::string&)> log;
    bool logged = false;
    bool exports_published = false;
    // Lazy: the host is read (and the salt file created) on the first iphlpapi call, never at registration.
    X64IpHelperOptions opts;
    bool ready = false;
    void Init() {
        if (ready) return;
        ready = true;
        net = opts.source ? std::move(*opts.source) : QueryHostNetwork();
        salt = opts.salt ? *opts.salt : LoadOrCreateSalt(SaltPath(opts.salt_path));
        log = std::move(opts.log);
    }

    std::vector<const X64NetAdapter*> Cards(bool only_up) const {
        std::vector<const X64NetAdapter*> v;
        for (const auto& a : net.adapters)
            if (!only_up || a.up) v.push_back(&a);
        std::stable_sort(v.begin(), v.end(), [](auto* x, auto* y) { return x->index < y->index; });
        return v;
    }
    void LogOnce(const std::vector<const X64NetAdapter*>& cards) {
        if (logged) return;
        logged = true;
        const std::string line = MaskedLine(cards);
        if (log) log(line);
        else std::fprintf(stderr, "%s\n", line.c_str());
    }
};

void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }

// The anti-tamper resolves ws2_32!inet_addr and iphlpapi!SendARP by name hash over the loader's export tables right
// after GetAdaptersInfo. Publishing them at registration time would change the export tables the game walks during
// startup (the step budget of the earlier clock check moves by over a million steps), so it happens here, once,
// at the first GetAdaptersInfo, which is the first moment the game can need them.
void PublishExports(X64HybridExecutor& e, bool& published) {
    if (published) return;
    published = true;
    e.AddLoaderExport("ws2_32.dll", "inet_addr");
    e.AddLoaderExport("iphlpapi.dll", "SendARP");
}

} // namespace

void RegisterX64IpHelperShims(X64HybridExecutor& ex, X64IpHelperOptions options) {
    auto st = std::make_shared<State>();
    st->opts = std::move(options);

    // Writes `blob` (built for the guest VA `base`) into the guest buffer, or reports the needed size.
    // DWORD GetAdaptersInfo(PIP_ADAPTER_INFO AdapterInfo, PULONG SizePointer)
    ex.RegisterImport("GetAdaptersInfo", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        std::lock_guard<std::mutex> lk(st->mu);
        st->Init();
        const uint64_t buf = e.Arg(0), sizep = e.Arg(1);
        uint32_t have = 0;
        if (!sizep || !e.ReadU32(sizep, have)) { Ret(cpu, kErrorInvalidParameter); return true; }
        const auto cards = st->Cards(true);
        st->LogOnce(cards);
        if (cards.empty()) { Ret(cpu, kErrorNoData); return true; }
        Blob b = BuildAdapterInfo(buf, cards, st->salt);
        if (!buf || have < b.b.size()) {
            e.WriteU32(sizep, static_cast<uint32_t>(b.b.size()));
            Ret(cpu, kErrorBufferOverflow);
            return true;
        }
        if (!e.WriteMem(buf, b.b.data(), b.b.size())) { Ret(cpu, kErrorInvalidParameter); return true; }
        e.WriteU32(sizep, static_cast<uint32_t>(b.b.size()));
        Ret(cpu, kNoError);
        return true;
    });

    // ULONG GetAdaptersAddresses(ULONG Family, ULONG Flags, PVOID Reserved, PIP_ADAPTER_ADDRESSES, PULONG SizePointer)
    ex.RegisterImport("GetAdaptersAddresses", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        std::lock_guard<std::mutex> lk(st->mu);
        st->Init();
        const uint32_t family = static_cast<uint32_t>(e.Arg(0)), flags = static_cast<uint32_t>(e.Arg(1));
        const uint64_t buf = e.Arg(3), sizep = e.Arg(4);
        uint32_t have = 0;
        if (!sizep || !e.ReadU32(sizep, have) || (family != kFamUnspec && family != kWinAfInet && family != kWinAfInet6)) {
            Ret(cpu, kErrorInvalidParameter);
            return true;
        }
        const auto cards = st->Cards(false);
        st->LogOnce(st->Cards(true));
        if (cards.empty()) { Ret(cpu, kErrorNoData); return true; }
        Blob b = BuildAdapterAddresses(buf, cards, st->salt, family, flags);
        if (!buf || have < b.b.size()) {
            e.WriteU32(sizep, static_cast<uint32_t>(b.b.size()));
            Ret(cpu, kErrorBufferOverflow);
            return true;
        }
        if (!e.WriteMem(buf, b.b.data(), b.b.size())) { Ret(cpu, kErrorInvalidParameter); return true; }
        e.WriteU32(sizep, static_cast<uint32_t>(b.b.size()));
        Ret(cpu, kNoError);
        return true;
    });

    // ws2_32!inet_addr (pure parsing, no socket): AoMRT_s.exe's anti-tamper finds it by the name hash
    // 0x6a0d60e7cc4cbcf3 over the loader's export tables, right after GetAdaptersInfo, to turn the gateway /
    // address strings of IP_ADDR_STRING into numbers. unsigned long inet_addr(const char*): network order,
    // INADDR_NONE (0xFFFFFFFF) on a malformed string. Windows accepts a.b.c.d, a.b.c, a.b, a, with 0x / 0 prefixes.
    ex.AddLoaderExport("ws2_32.dll", "inet_addr");
    ex.AddLoaderExport("iphlpapi.dll", "SendARP");
    ex.RegisterImport("inet_addr", [](X64CpuState& cpu, X64HybridExecutor& e) {
        in_addr a{};
        const std::string str = e.ReadCString(e.Arg(0), 64);
        Ret(cpu, inet_aton(str.c_str(), &a) ? a.s_addr : 0xFFFFFFFFu);
        return true;
    });

    // DWORD SendARP(IPAddr DestIP, IPAddr SrcIP, PULONG pMacAddr, PULONG PhyAddrLen): AoMRT_s.exe's anti-tamper
    // calls it (found by the name hash 0x01e57fd1b2f58e88) with the addresses of IP_ADDR_STRING entries. The
    // host's own addresses answer with that card's MAC (as Windows does); others come from the ARP cache.
    // A host not in the cache is ERROR_GEN_FAILURE (same subnet) / ERROR_BAD_NET_NAME (elsewhere): nothing is sent.
    ex.RegisterImport("SendARP", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        std::lock_guard<std::mutex> lk(st->mu);
        st->Init();
        const uint32_t dest = static_cast<uint32_t>(e.Arg(0));
        const uint64_t mac_va = e.Arg(2), len_va = e.Arg(3);
        uint32_t have = 0;
        if (!mac_va || !len_va || !e.ReadU32(len_va, have) || dest == 0 || dest == 0xFFFFFFFFu) { Ret(cpu, kErrorInvalidParameter); return true; }
        std::array<uint8_t, 4> ip;
        std::memcpy(ip.data(), &dest, 4);
        std::optional<std::array<uint8_t, 6>> mac;
        bool same_subnet = false;
        for (const auto& a : st->net.adapters)
            for (const auto& v : a.v4) {
                uint32_t addr, mask;
                std::memcpy(&addr, v.addr.data(), 4);
                std::memcpy(&mask, v.mask.data(), 4);
                if (addr == dest) mac = a.mac;
                if ((addr & mask) == (dest & mask)) same_subnet = true;
            }
        if (!mac)
            for (const auto& [k, m] : st->net.arp)
                if (k == ip) { mac = m; break; }
        if (!mac) { Ret(cpu, same_subnet ? 31 : 67); return true; }
        if (have < 6) { e.WriteU32(len_va, 6); Ret(cpu, kErrorBufferOverflow); return true; }
        e.WriteMem(mac_va, mac->data(), 6);
        e.WriteU32(len_va, 6);
        Ret(cpu, kNoError);
        return true;
    });

    // DWORD GetIpForwardTable(PMIB_IPFORWARDTABLE pIpForwardTable, PULONG pdwSize, BOOL bOrder)
    ex.RegisterImport("GetIpForwardTable", [st](X64CpuState& cpu, X64HybridExecutor& e) {
        std::lock_guard<std::mutex> lk(st->mu);
        st->Init();
        const uint64_t buf = e.Arg(0), sizep = e.Arg(1);
        uint32_t have = 0;
        if (!sizep || !e.ReadU32(sizep, have)) { Ret(cpu, kErrorInvalidParameter); return true; }
        const auto cards = st->Cards(true);
        const auto t = BuildForwardTable(cards, st->net.tunnel_defaults);
        uint32_t rows = 0;
        std::memcpy(&rows, t.data(), 4);
        if (rows == 0) { Ret(cpu, kErrorNoData); return true; }
        if (!buf || have < t.size()) {
            e.WriteU32(sizep, static_cast<uint32_t>(t.size()));
            Ret(cpu, kErrorInsufficientBuffer);
            return true;
        }
        if (!e.WriteMem(buf, t.data(), t.size())) { Ret(cpu, kErrorInvalidParameter); return true; }
        e.WriteU32(sizep, static_cast<uint32_t>(t.size()));
        Ret(cpu, kNoError);
        return true;
    });
}

} // namespace macky
